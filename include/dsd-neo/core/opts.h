// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Core decoder options structure (`dsd_opts`).
 *
 * Hosts the full `dsd_opts` definition so modules that need configuration
 * fields can include it directly.
 */

#ifndef DSD_NEO_INCLUDE_DSD_NEO_CORE_OPTS_H_H
#define DSD_NEO_INCLUDE_DSD_NEO_CORE_OPTS_H_H

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/analog_tone.h>
#include <dsd-neo/core/frontend_types.h>
#include <dsd-neo/core/iq_replay_checkpoint.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/real_if_settings.h>
#include <dsd-neo/core/receive_types.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <dsd-neo/platform/platform.h>
#ifdef __cplusplus
#include <dsd-neo/core/safe_api.h>
#endif
#include <dsd-neo/dsp/resampler.h>
#include <dsd-neo/dsp/unflushed_retune.h>
#include <dsd-neo/platform/audio.h>
#include <dsd-neo/platform/pcm_stream.h>
#include <dsd-neo/platform/sndfile_fwd.h>
#include <dsd-neo/platform/sockets.h>
#include <dsd-neo/runtime/analog_channel.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* The longest RTL-SDR USB serial an input can name (dsd_rtl_serial_is_valid()), in bytes. An RTL2832U's EEPROM holds
   its three USB strings in far less; this bound keeps `index=N,serial=...` inside the 256-byte I/Q metadata field. */
#define DSD_RTL_SERIAL_MAX            127

/* Extra UDP ports a site can route onto the LRRP decoder with --lrrp-extra-port or the
   mode.dmr_lrrp_ports config key; see core/lrrp_ports.h for the shared helpers. */
#define DSD_LRRP_EXTRA_PORT_MAX       8

/* UDP ports linked to the manufacturer-specific DMR compressed-header port indices 95-127 with
   --dmr-udp-comp-port or the mode.dmr_udp_comp_ports config key; see core/udp_comp_ports.h. */
#define DSD_UDP_COMP_PORT_MAP_ENTRIES 33

/**
 * @brief Audio input source types.
 *
 * These values identify how audio samples are acquired by the decoder.
 */
typedef enum DSD_ATTR_PACKED {
    AUDIO_IN_PULSE = 0,      ///< PulseAudio input
    AUDIO_IN_STDIN = 1,      ///< Standard input (pipe)
    AUDIO_IN_WAV = 2,        ///< WAV/audio file via libsndfile
    AUDIO_IN_RTL = 3,        ///< RTL-SDR dongle (or RTL-TCP)
    AUDIO_IN_SYMBOL_BIN = 4, ///< Dibit symbol capture .bin file
    AUDIO_IN_UDP = 6,        ///< UDP PCM16LE stream
    AUDIO_IN_TCP = 8,        ///< TCP PCM16LE stream
    AUDIO_IN_NULL = 9,       ///< No audio device (special modes)
    AUDIO_IN_SYMBOL_FLT = 44 ///< Float symbol .raw/.sym file
} dsd_audio_in_type;

/* Which settings of dsd_opts_next_start wait for the next start. */
enum {
    DSD_NEXT_START_FRONTEND = 1U << 0,
    DSD_NEXT_START_TRUNK_SCAN = 1U << 1,
    DSD_NEXT_START_TRUNK_SCAN_TARGETS = 1U << 2,
    DSD_NEXT_START_TRUNK_SCAN_IDLE_DWELL = 1U << 3,
    DSD_NEXT_START_TRUNK_SCAN_ACTIVITY_HOLD = 1U << 4,
    DSD_NEXT_START_CHANNEL_MAP = 1U << 5,
    DSD_NEXT_START_BAND_PLAN = 1U << 6,
};

/**
 * @brief Settings a runtime config apply asked for that only a restart puts in place (issue #671).
 *
 * The session keeps running the values in dsd_opts; every save writes these instead
 * (dsd_snapshot_opts_to_user_config()), so the restart the apply asks for runs them. A field is held while its
 * DSD_NEXT_START_* bit is set in @c pending: an apply that names the running value again, or a command that sets the
 * running one (a channel-map import or clear), drops it. Runtime only; never loaded.
 */
typedef struct {
    uint32_t pending; /**< DSD_NEXT_START_* bits. */
    dsd_frontend_kind frontend_kind;
    int trunk_scan_enabled;
    int trunk_scan_idle_dwell_ms;
    int trunk_scan_activity_hold_ms;
    /* The whole list spec waits as one (DSD_NEXT_START_TRUNK_SCAN_TARGETS): paths and start states (issue #697). */
    dsd_trunk_scan_list_spec trunk_scan_lists[DSD_TRUNK_SCAN_MAX_LISTS];
    int trunk_scan_list_count;
    char chan_in_file[1024];
    char p25_bandplan_in_file[1024];
} dsd_opts_next_start;

/* The NFM max gap in ms (dsd_opts.analog_record_max_gap_ms, issue #756): the default, which is off (the carrier's
   200 ms hangover, DSD_ANALOG_CARRIER_HANGOVER_MS, joins no pause), and the largest value the CLI, the INI, the app
   command and the API take. A value outside 0 to the largest is refused, never clamped. */
#define DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS 200
#define DSD_ANALOG_RECORD_MAX_GAP_MAX_MS     10000

/* The NFM recording pre-roll in ms (dsd_opts.analog_record_preroll_ms, issue #668): how much of the allowed audio just
   before a reception a new per-call recording opens with. The default, and the largest value the CLI, the INI, the app
   command and the API take; 0 is off. A value outside 0 to the largest is refused, never clamped. */
#define DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS 200
#define DSD_ANALOG_RECORD_PREROLL_MAX_MS     1000

/* The scan skip-silent reading length in ms (dsd_opts.scan_skip_silent_ms, #834), an expert setting: 0 is the
   calibrated reading, else the shortest and longest length the CLI and the INI take. A value outside them is refused,
   never clamped. */
#define DSD_SCAN_SKIP_SILENT_MS_MIN          10
#define DSD_SCAN_SKIP_SILENT_MS_MAX          500

/** @brief Return 1 when @p ms is a skip-silent reading length the CLI or the INI may store: 0, or MIN..MAX. */
static inline int
dsd_scan_skip_silent_ms_is_valid(long ms) {
    return ms == 0 || (ms >= DSD_SCAN_SKIP_SILENT_MS_MIN && ms <= DSD_SCAN_SKIP_SILENT_MS_MAX);
}

struct dsd_opts {
#ifdef __cplusplus
    dsd_opts() noexcept { DSD_MEMSET(this, 0, sizeof(*this)); }
#endif

    // Pointers and wide-aligned members first (minimize padding)
    FILE* mbe_in_f;
    SNDFILE* audio_in_file;
    SF_INFO* audio_in_file_info;
    /* The stdin input's one reader (`-i -`, raw PCM16LE mono), which every consumer of stdin shares: the symbol path's
       bounded read and the M17 encoder's blocking read (issue #667 D12). */
    dsd_pcm_stream* audio_in_stdin;
    SNDFILE* audio_out_file;
    SF_INFO* audio_out_file_info;
    FILE* mbe_out_f;
    FILE* mbe_out_fR; //second slot on a TDMA system
    /* MBE capture runtime state beside the handles it describes (issue #661), never a user setting: the realtime
       monotonic second before which a failed creation is not retried, the open capture's owner (dsd_mbe_out_owner_of();
       0 for a handle the capture writer did not create) and record format (dsd_mbe_out_format), and whether the current
       run of failed creations has been reported. */
    double mbe_out_retry_at;
    double mbe_out_retry_atR;
    int mbe_out_owner;
    int mbe_out_ownerR;
    int mbe_out_format;
    int mbe_out_formatR;
    int mbe_out_fail_logged;
    int mbe_out_fail_loggedR;
    FILE* symbol_out_f;
    FILE* frame_log_f;                    // optional frame-trace sink
    FILE* p25_sm_log_f;                   // optional P25 state-machine diagnostic sink
    unsigned int p25_sm_log_generation;   // the open of p25_sm_log_f (dsd_p25_sm_log_generation())
    time_t symbol_out_file_creation_time; //time the symbol out file was created
    SNDFILE* wav_out_f;
    SNDFILE* wav_out_fR;
    // Decode time the per-call WAV in wav_out_f / wav_out_fR was opened, 0 before the first open. A recording switched
    // on after its call began holds only what followed, so its rdio-scanner sidecar starts here, not at the call's start.
    time_t wav_out_open_time;
    time_t wav_out_open_timeR;
    // Per-call slot files whose last open failed (a full disk): bit 0 wav_out_f, bit 1 wav_out_fR. The slot's next call
    // end opens it again, rather than leaving the slot unrecorded for the rest of the run (issue #708).
    int wav_out_reopen;
    /* 1: a call whose frequency is known (at least 1 kHz) is exported to the rdio-scanner system numbered by that
       frequency in kHz, rounded down, unless an analog call takes rdio_analog_system_id (issue #931); 0 (default): every
       call keeps rdio_system_id / rdio_analog_system_id. Kept beside wav_out_reopen, where it fills an alignment hole. */
    int rdio_system_by_frequency;
    SNDFILE* wav_out_raw;
    double rtl_pwr;
    dsd_audio_stream* audio_in_stream;   /* Primary audio input stream */
    dsd_audio_stream* audio_out_stream;  /* Primary audio output stream (digital) */
    dsd_audio_stream* audio_out_streamR; /* Secondary audio output stream (slot 2/right) */
    dsd_audio_stream* audio_raw_out;     /* Raw/analog audio output stream (48kHz) */
    FILE* symbolfile;
    void* udp_in_ctx; // opaque UDP input context
    /* The UDP input's counts as the decoder thread last copied them from the input, which counts on its receive thread
       (udp_input.c); written by the decoder thread only, so a UI snapshot of the options never races the receiver. */
    unsigned long long udp_in_packets; // received datagrams
    unsigned long long udp_in_bytes;   // received bytes
    unsigned long long udp_in_drops;   // dropped samples due to ring overflow
    tcp_input_ctx* tcp_in_ctx;         ///< TCP audio input context (cross-platform)
    double rtl_squelch_level;
    /* The squelch's mode (dsd_squelch_mode, core/power.h) and, under AUTO, its margin over the floor the demodulator
       learns, in whole dB. LEVEL gates at rtl_squelch_level; under AUTO rtl_squelch_level keeps the last level for a
       switch back. Gate through the runtime/squelch.h helpers, never by comparing rtl_pwr to rtl_squelch_level. */
    int rtl_squelch_mode;
    int rtl_squelch_margin_db;
    /* 1 once --squelch set the squelch: an input spec's sql field then leaves it (dsd_squelch_spec_field_apply()). */
    int rtl_squelch_cli_set;
    /* The analog default squelch (--squelch-analog-default, issue #899): an AUTO or NOISE setting with its N, run on an
       analog channel of a radio input while nothing set a squelch explicitly (dsd_squelch_analog_default_sync(),
       runtime/squelch.h); LEVEL while the option is absent or off. The decoder thread owns the rest:
       squelch_default_state is a dsd_squelch_default_state, and while it is APPLIED the rtl_squelch_* fields above hold
       the default and the squelch_default_base_* fields the setting they held before it; squelch_default_moved is 1
       once something else wrote the fields over an applied default, until a sync says so to its caller, who pushes.
       squelch_am_auto_noted is 1 while a NOISE setting runs as AUTO on a standalone AM monitor of a radio input, once
       its notice was logged. */
    int squelch_default_mode;
    int squelch_default_margin_db;
    int squelch_default_state;
    int squelch_default_moved;
    double squelch_default_base_level;
    int squelch_default_base_mode;
    int squelch_default_base_margin_db;
    int squelch_am_auto_noted;
    /* Minimum seconds between repeated low-level warnings. */
    int input_warn_cooldown_sec;
    double input_warn_db;
    time_t last_input_warn_time; // decode time of the last input-level warning
    // P25 SM unified follower configuration (CLI values override environment defaults)
    // Values <= 0 mean "unset" and will defer to environment or defaults.
    double p25_vc_grace_s;             // seconds after tune before eligible for VC->CC return
    double p25_min_follow_dwell_s;     // minimum seconds to dwell after first voice
    double p25_grant_voice_to_s;       // max seconds to wait from grant until voice before returning
    double p25_force_release_extra_s;  // safety-net extra seconds beyond hangtime
    double p25_force_release_margin_s; // safety-net hard margin seconds beyond extra
    double p25_p1_err_hold_pct;        // P25p1 IMBE error average threshold (percent) to extend hang
    double p25_p1_err_hold_s;          // additional seconds to hold when threshold exceeded
    uint64_t iq_capture_max_bytes;
    dsd_resampler_state input_resampler;

    // Scalars and smaller integers
    int onesymbol;
    int errorbars;
    int datascope;
    int verbose;
    int p25enc;
    int p25lc;
    int p25status;
    int p25tg;
    int scoperate;
    int audio_in_fd;
    uint32_t rtlsdr_center_freq;
    int rtlsdr_ppm_error;
    int audio_out_fd;
    int audio_out_type;            // 0 for pulse, 1 for file/stdout, 8 for UDP
    int audio_output_async_policy; // async mode applied to currently open local output streams
    int split;
    int playoffset;
    int playoffsetR;
    float audio_gain;
    float audio_gainR;
    float audio_gainA;
    int audio_out;
    int dmr_stereo_wav;  //per-call wav file use (rename later)
    int static_wav_file; //single static wav file for decoding duration
    int rdio_mode;       //0=off, 1=dirwatch, 2=api, 3=both
    int rdio_system_id;  //rdio-scanner system id used for API upload, 0..2147483647 (issue #931; refused outside)
    int rdio_upload_timeout_ms;
    int rdio_upload_retries;
    int rdio_api_delete_after_upload; //delete per-call WAV after successful API-only upload
    /* The rdio-scanner system an analog call (any DSD_SYNC_ANALOG row: NFM, AM, audio input) is exported to, 0..2147483647
       (issue #668); 0 uses rdio_system_id. */
    int rdio_analog_system_id;
    /* The rdio-scanner talkgroup of an analog call heard with no frequency (audio input), 0..2147483647 (issue #668); 0
       leaves such calls unexported. A call with a frequency is exported under it in kHz. */
    int rdio_analog_talkgroup;
    /* The rdio-scanner talkgroup of a digital call with no talkgroup and no known frequency (audio input),
       0..2147483647 (issue #888); 0 leaves such calls unexported. */
    int rdio_unknown_talkgroup;
    int record_unknown_only; // record only calls with no talkgroup row: a listed row records nothing (issue #708)
    /* The longest pause, in ms, one conventional analog call (its history row and per-call WAV) survives (issue #756);
       the pause is written as silence. At most DSD_ANALOG_CARRIER_HANGOVER_MS (200, the default) turns it off: the
       call ends when the carrier's hangover does. */
    int analog_record_max_gap_ms;
    /* The NFM per-call recording's pre-roll in ms (issue #668); 0 is off. While it and -P are on, the monitor hands the
       engine each block before its sink gate too (dsd_analog_call_block::heard). */
    int analog_record_preroll_ms;
    int serial_baud;
    int serial_fd;
    int resume;
    int frame_dstar;
    int frame_x2tdma;
    int frame_p25p1;
    int frame_p25p2;
    int inverted_p2;
    int p2counter;
    int frame_nxdn48;
    int frame_nxdn96;
    int frame_dmr;
    int frame_provoice;
    int mod_c4fm;
    int mod_qpsk;
    int mod_gfsk;
    /* Explicit -m3 P25p2 C4FM path; keeps its 10-SPS timing eligible for P25p2 sync. */
    int mod_p25p2_c4fm;
    /* P25p2-specific -m2/M selection; pins the strict matcher to the 6000-symbol profile. */
    int mod_p25p2_profile_lock;
    /* When set by an explicit modulation selection (CLI -mc/-mg/-mq/-m2/-m3 or the
       interactive P25p2 helper), pin the demod path and disable auto modulation
       switching/overrides. 0=auto (default), 1=locked. */
    int mod_cli_lock;
    int inverted_x2tdma;
    int inverted_dmr;
    int ssize;
    int msize;
    int playfiles;
    int m17encoder;
    int m17encoderbrt;
    int m17encoderpkt;
    int m17decoderip;
    int delay;
    int use_cosine_filter;
    // User override for undeciphered P25 audio; crypto resolution must not mutate it.
    int unmute_encrypted_p25;
    int rtl_dev_index;
    /* The RTL-SDR's USB serial when the input names its dongle by serial (dsd_rtl_device_field_parse()), "" when it
       names it by rtl_dev_index. A serial is looked up again at every open; rtl_dev_index then holds the index found. */
    char rtl_dev_serial[DSD_RTL_SERIAL_MAX + 1];
    int rtl_gain_value;
    int rtl_volume_multiplier;
    /* Generic input volume multiplier for non-RTL inputs (Pulse/WAV/TCP/UDP). */
    int input_volume_multiplier;
    /* Bumped each time a PCM input stream (re)opens (dsd_opts_note_pcm_stream(): openAudioInput(), a TCP reconnect,
       and dsd_opts_reset_pcm_input_state(), which every input switch runs): what the PCM noise squelch learned belongs
       to one stream (issues #628, #634). */
    uint32_t pcm_input_generation;
    /* Bumped each time dsd_opts_apply_input_sample_rate() changes the PCM input rate, provisional changes a transaction
       later restores included: a monitor block that collects samples on both sides of one is mixed-rate, and neither
       plays nor goes to the -6 WAV (issue #633). */
    uint32_t input_rate_generation;
    int rtl_udp_port;
    /* Control/telemetry API (docs/api.md) listening port; 0 disables the server. */
    int api_port;
    /* Base DSP bandwidth for RTL path in kHz (dsd_analog_rtl_dsp_bw_is_selectable(): 4, 6, 8, 12, 16, 24, 48 or 72).
       Influences capture rate planning. Not the hardware tuner IF bandwidth. */
    int rtl_dsp_bw_khz;
    /* Where rtl_dsp_bw_khz came from (enum dsd_rtl_dsp_bw_source). Every writer of rtl_dsp_bw_khz sets it, and every
       snapshot that puts rtl_dsp_bw_khz back puts it back too. An I/Q replay's rate plan reads it: only an explicit
       request beats the bandwidth a sidecar recorded (issue #701). */
    int rtl_dsp_bw_source;
    int rtl_bias_tee;       /* 1 to enable RTL-SDR bias tee (if supported) */
    int soapy_bandwidth_hz; /* -1=profile/default, 0=driver automatic, >0 explicit Soapy hardware bandwidth */
    /* Digital FSK stream resampling: 0=auto (only for non-integer SPS), 1=on, 2=off.
       Values match enum dsd_digital_resample_mode. */
    int digital_resample_mode;
    int rtl_started;
    /* Mark when RTL-SDR stream must be destroyed/recreated to apply changes
       that cannot be updated live (e.g., device index, bandwidth, manual gain). */
    int rtl_needs_restart;
    /* The front-end settings (issue #1072). An environment variable gives each its value at the start
       (dsd_apply_start_environment_to_opts()); from there on these fields are the setting, which a stream takes at its
       open, the menu shows and changes, and a restart keeps. A config also names, and a save writes, the first three;
       the shift and the gain last for the session. */
    int rtl_auto_ppm;    /* carrier/tracking-based auto-PPM (0=off, 1=on) */
    int rtl_iq_balance;  /* I/Q image suppression (0=off, 1=on) */
    int rtl_iq_dc_block; /* I/Q DC blocker (0=off, 1=on) */
    int rtl_iq_dc_shift; /* the DC blocker's shift k, 6..15; 0 is the default (dsd_opts_iq_dc_shift()) */
    float rtl_ted_gain;  /* CQPSK timing loop gain, 0.01..0.5; 0 leaves it automatic (dsd_opts_ted_gain()) */
    int monitor_input_audio;
    int analog_only;
    /* Analog demodulator kind (dsd_analog_demod): set by the decode presets (and restored with the scan-settings
       snapshot when a typed row is left); no width, CLI or menu code writes it directly. */
    int analog_demod;
    /* Configured analog channel widths in Hz (runtime/analog_channel.h ranges). 0 = the kind's default,
       not an explicit request, and not saved. An explicit width, or the AM default, forces the channel filter on;
       the unset NFM default keeps the historical enable rule. */
    int analog_nfm_bandwidth_hz;
    int analog_am_bandwidth_hz;
    /* The CTCSS/DCS receive policy (issue #527): dsd_tone_filter_mode (0 off, 1 allow, 2 block) and its list, both in
       <dsd-neo/core/analog_tone.h>. Off keeps the list. Only the analog FM monitor applies it; a scan row's own policy
       runs over these while the row is on air, so a save reads them from the configured view. */
    int analog_tone_filter;
    dsd_tone_set analog_tone_set;
    dsd_receive_policy receive;
    int pulse_raw_rate_in;
    int pulse_raw_rate_out;
    int pulse_digi_rate_in;
    int pulse_digi_rate_out;
    int pulse_raw_in_channels;
    int pulse_raw_out_channels;
    int pulse_digi_in_channels;
    int pulse_digi_out_channels;
    int pulse_flush;

    int reset_state;
    int payload;
    int frame_log_open_error_reported;   // guard repeated open error spam
    int frame_log_write_error_reported;  // guard repeated write error spam
    int p25_sm_log_open_error_reported;  // guard repeated open error spam
    int p25_sm_log_write_error_reported; // guard repeated write error spam
    unsigned int dPMR_curr_frame_is_encrypted;
    int dPMR_next_part_of_superframe;
    int inverted_dpmr;
    int frame_dpmr;
    /* DMR: when set, relax CRC gating (ignore final CRC when no irrecoverable errors).
       Off by default; enabled via -F like other protocols. */
    uint8_t dmr_crc_relaxed_default;
    uint8_t dmr_debug_burst;
    uint8_t dmr_debug_unsynced;
    uint8_t call_alert_events;
    int frame_ysf;
    int inverted_ysf;
    int frame_m17;
    int inverted_m17;
    int frame_tetra;  /**< 1 = attempt TETRA NDB sync detection */
    int tetra_uplink; /**< 1 with --tetra-uplink: normal bursts are uplink NUBs; control uplink bursts are sought. */
    int tetra_net_preset; /**< 1 when --tetra-net gave the network identity below, used until a BSCH supplies one. */
    uint16_t tetra_net_mcc;
    uint16_t tetra_net_mnc;
    uint8_t tetra_net_colour;
    int call_alert;

    // rigctl / sockets / streaming
    dsd_socket_t rigctl_sockfd;
    int use_rigctl;
    int rigctlportno;
    /* The frequency the rigctl peer last accepted on this connection, from any tune (an entry, a scan, trunking); 0
       when none was sent since it connected. Written on the decoder thread (the watchdog's under the tick guard), read
       by the frontends from the options snapshot: the terminal's Frequency... row on audio input (issue #671), where
       rtlsdr_center_freq holds a made-up startup centre until a tune. */
    uint32_t rigctl_sent_freq_hz;
    dsd_socket_t udp_sockfd;  //digital
    dsd_socket_t udp_sockfdA; //analog 48k1
    int udp_portno;
    dsd_socket_t udp_in_sockfd; // bound UDP socket for input
    int udp_in_portno;          // bind port (default 7355)
    int m17_use_ip;             //if enabled, open UDP and broadcast IP frame
    int m17_portno;             //default is 17000
    dsd_socket_t m17_udp_sock;  //actual UDP socket for M17 to send to
    /* The socket the M17 UDP/IP frame receiver (-fU) binds, its own: the UDP audio output keeps udp_sockfd. */
    dsd_socket_t m17_ip_rx_sock;
    dsd_socket_t tcp_sockfd;
    int tcp_portno;
    int rtltcp_enabled;  // 1 when using rtl_tcp backend
    int rtltcp_portno;   // default 1234
    int rtltcp_autotune; // 1 to enable rtl_tcp network auto-tuning (adaptive buffering)
    int wav_sample_rate;
    int staged_file_sample_rate;
    /* The raw PCM rate (from -s or a config's file rate) that a running WAV's header rate replaced in wav_sample_rate,
       or 0. A switch away from that WAV opens the next PCM input at it again (dsd_audio_switch_input(), issue #634). */
    int wav_header_replaced_rate;
    int wav_interpolator;
    int wav_decimator;
    float input_upsample_prev;
    int input_upsample_len;
    int input_upsample_pos;
    int input_upsample_tail_blocks;
    int input_upsample_prev_valid;
    int trunk_enable;     // trunking owner is enabled
    int trunk_is_tuned;   // tuner is currently on a trunked voice channel
    float trunk_hangtime; //hangtime in seconds before tuning back to CC
    int scanner_mode;     //experimental -- use the channel map as a conventional scanner, quicker tuning, but no CC
    int trunk_scan_enabled;
    /* Issue #518: the scan row scope these options last took a row's options under (dsd_scan_mode_options());
       dsd_state::scan_row_scope_seq carries the same number, so a frontend reading both snapshots can tell they are
       of one row's visit. Runtime only, never saved. */
    uint32_t scan_row_scope_seq;
    int trunk_scan_idle_dwell_ms;
    int trunk_scan_activity_hold_ms;
    int scan_voice_only;
    /* Session-wide (#834): skip a silent conventional scan channel after a quick RF check. Never a scan-row option. */
    int scan_skip_silent;
    /* Session-wide (#834): the length of the skip-silent reading in ms, which the quiet check rounds up to whole 10 ms
       slices. 0 is the calibrated reading; else DSD_SCAN_SKIP_SILENT_MS_MIN..DSD_SCAN_SKIP_SILENT_MS_MAX. Never a
       scan-row option. */
    int scan_skip_silent_ms;
    int scan_voice_qualify_ms;
    int scan_voice_hold_ms;
    /* 0 disables; else 1000..3600000 ms cap on one scan-target visit (issue #507) */
    int scan_max_visit_ms;
    int setmod_bw;
    int slot_preference;
    int slot1_on;
    int slot2_on;
    int use_lpf;
    int use_hpf;
    int use_pbf;
    int use_hpf_d;
    int floating_point;
    float input_upsample_buf[6];
    dsd_frontend_common_display_opts frontend_display;
    dsd_frontend_terminal_display_opts frontend_terminal_display;
    short int mbe_out;  //flag for mbe out, don't attempt fclose more than once
    short int mbe_outR; //flag for mbe out, don't attempt fclose more than once
    short int dmr_mono; //select the DMR single-slot decoder and mono audio path
    short int dmr_stereo;
    short int lrrp_file_output;
    int lrrp_extra_port_count; //number of entries used in lrrp_extra_ports
    short int dmr_mute_encL;
    short int dmr_mute_encR;
    short int aggressive_framesync;
    // Small flags and bytes
    dsd_audio_in_type audio_in_type; ///< Audio input source (see dsd_audio_in_type)
    dsd_frontend_kind frontend_kind;
    uint8_t show_keys;               //show radio key/keystream material in CLI/status output (0=redacted)
    uint8_t symbol_out_file_is_auto; //if the user hit the R key
    /* 1: the run opens symbol_out_file as its capture when it starts (-c; issue #1023). A request of one session:
       cleared when the open is tried, when a run ends, when a bootstrap starts or returns without a run, and by
       dsd_engine_release_outputs(). */
    uint8_t symbol_out_open_at_start;
    /* 1 once the run's start created or found mbe_out_dir (-d) as a folder, or a capture was created in it later (a
       folder made after the start failed it); a frontend names the folder only then. */
    uint8_t mbe_out_dir_ready;
    uint8_t reverse_mute;
    uint8_t dmr_dmrla_is_set; //flag to tell us dmrla is set by the user
    uint8_t dmr_dmrla_n;      //n value for dmrla
    uint8_t dmr_le;           //late entry
    uint8_t trunk_use_allow_list;
    uint8_t trunk_tune_group_calls;
    uint8_t trunk_tune_private_calls;
    uint8_t trunk_tune_data_calls;
    uint8_t trunk_tune_enc_calls;
    uint8_t persist_tg_lockouts; // Save quick user lockouts to the configured global group list.
    /* Flag set when any CLI explicitly enables or disables trunking (e.g., -T, -Y). */
    uint8_t trunk_cli_seen;
    /* Flag set when the command line names the input (-i), which replaces a loaded config's [input] (issue #743). */
    uint8_t input_cli_seen;
    /* Flag set when getopt reads -s, the file input's rate, which a loaded config's file rate then does not replace
       (bootstrap; issue #931). */
    uint8_t input_rate_cli_seen;
    uint8_t p25_lcw_retune;
    uint8_t p25_prefer_candidates;
    uint8_t use_dsp_output;
    uint8_t dmr_t3_heuristic_fill;
    // IQ capture and replay
    uint8_t iq_capture_requested; /* 1 if --iq-capture was provided */
    uint8_t iq_replay_requested;  /* 1 if --iq-replay was provided */
    uint8_t iq_replay_loop;       /* 1 if --iq-loop was provided */
    uint8_t iq_replay_active;     /* 1 while replay stream is active */
    uint8_t iq_replay_rate_mode;  /* DSD_IQ_REPLAY_RATE_* */
    uint8_t iq_capture_format;    /* DSD_IQ_FORMAT_*, or DSD_IQ_CAPTURE_FORMAT_AUTO */
    /* During an I/Q replay, the channel centre in Hz the samples being decoded were captured on: the replay batch tag's,
       which a recorded RETUNE moves (issue #575). 0 when none. The decoder thread writes it from the read path, as it
       does rtl_pwr, a live read never does, and every stop of the RTL stream clears it. rtlsdr_center_freq keeps the
       capture's opening centre meanwhile; read the tuned frequency through dsd_opts_tuned_freq_hz(). */
    uint32_t iq_replay_center_freq;
    /* A run-time re-plan of an I/Q replay's rate chain (issue #701): app-control sets it, with the pending flag, for
       the one stream start that reopens the replay where the stopped one left it (rtl_stream_replay_checkpoint()), and
       clears it after that start. The stream start reads it from its copy of the options. */
    uint8_t iq_replay_resume_pending;
    dsd_iq_replay_checkpoint iq_replay_resume;
    /* A WAV replay of a receiver's real IF output (issue #947): --iq-replay-if marks the recording as one, and real_if
       says how to read it (--if-hz, --if-spectrum, --if-channel). */
    uint8_t iq_replay_real_if;
    /* --iq-replay-freq: the WAV recording's centre (the receiver's tuned frequency for an IF recording), which wins over
       what the recording says. iq_replay_freq_set is 1 when it was given; a value of 0 then means unknown. */
    uint8_t iq_replay_freq_set;
    uint32_t iq_replay_freq_hz;
    dsd_real_if_settings real_if;

    // Strings and paths (large trailing arrays)
    /* The Pulse/PortAudio input device by name ("" is the default), whole: one longer than DSD_AUDIO_DEVICE_NAME_MAX is
       refused where it is given, never cut. */
    char pa_input_idx[DSD_AUDIO_DEVICE_NAME_MAX + 1];
    /* The output device by name, held to the same limit. */
    char pa_output_idx[DSD_AUDIO_DEVICE_NAME_MAX + 1];
    char wav_out_dir[512];
    char rdio_api_key[256];
    char rr_username[128]; // RadioReference account; mirrored from config, never the password
    char rr_app_key[64];   // RadioReference application key; empty when the build bakes one in
    char mbe_in_file[1024];
    char audio_out_dev[1024];
    char mbe_out_dir[1024];
    char mbe_out_file[1024];
    char mbe_out_fileR[1024]; //second slot on a TDMA system
    char wav_out_file[1024];
    char wav_out_fileR[1024];
    char wav_out_file_raw[1024];
    char wav_journal_file[1024]; /* --wav-journal: the per-call recording journal (issue #708); "" for none */
    char symbol_out_file[1024];
    char symbol_out_open_path[1024]; /* the capture file symbol_out_f writes, named when it opened */
    char symbol_capture_last[1024];  /* the last capture closed this session: what Replay last replays (issue #634) */
    char lrrp_out_file[1024];
    uint16_t lrrp_extra_ports[DSD_LRRP_EXTRA_PORT_MAX];         //site-mapped UDP ports decoded as LRRP
    uint16_t dmr_udp_comp_ports[DSD_UDP_COMP_PORT_MAP_ENTRIES]; //port per compressed index 95-127, 0 unmapped
    char event_out_file[1024];
    char frame_log_file[1024];
    char p25_sm_log_file[1024];
    char szNumbers[1024]; //**tera 10/32/64 char str
    char serial_dev[1024];
    char output_name[1024];
    char rigctlhostname[1024];
    char rdio_api_url[1024];
    char rtl_udp_bindaddr[64];
    /* Control/telemetry API bind address (numeric IPv4, "" = 127.0.0.1) and shared-secret token. The token is
       resolved from --api-token, DSD_NEO_API_TOKEN or a token file at parse time, handed to the server at start
       and then wiped from here; published opts snapshots never carry it. */
    char api_bindaddr[64];
    char api_token[256];
    char udp_hostname[1024];
    char udp_in_bindaddr[1024];
    char m17_hostname[1024];
    char tcp_hostname[1024];
    char rtltcp_hostname[1024];
    char group_in_file[1024];
    char chan_in_file[1024];
    /* --dmr-chan-overrides (discussion #900 F3): the user's Tier III channels, applied over the channel map on the
       decoder thread before the first frame (dmr_t3_overlay_load_csv()). No INI key, never saved; "" for none. */
    char dmr_chan_overrides_file[1024];
    /* --trunk-scan/--trunk-scan-off or [trunk_scan] targets_csv(_N) and lists_off, in list order (issue #697). */
    dsd_trunk_scan_list_spec trunk_scan_lists[DSD_TRUNK_SCAN_MAX_LISTS];
    int trunk_scan_list_count;
    /* --trunk-scan-hold (issue #644): the id of the target the trunk scan starts parked on and holds, as a frequency
       typed by hand holds it; "" for none. The scan's start takes it, once. No INI key, never saved. Sized as a
       target id (dsd_trunk_scan_target::id). */
    char trunk_scan_hold_id[64];
    /* 1 when an option of this command line turned off the trunk scan a config enabled (the bootstrap's gating), so a
       refusal can name that cause. Runtime only, never saved. */
    int trunk_scan_off_by_cli;
    char src_in_file[1024];              // Source ID alias CSV
    char p25_bandplan_in_file[1024];     // --p25-bandplan / [trunking] p25_bandplan_csv
    char p25_bandplan_export_file[1024]; // --p25-bandplan-export: written once at clean shutdown
    dsd_opts_next_start next_start;      // what a config apply left for the next start (issue #671)
    char key_in_file[1024];
    dsd_airspy_config airspy;
    dsd_airspy_info airspy_info; /* Decoder-owned value snapshot. */
    int airspy_list;
    int rtl_list;            /* --rtl-list: list the RTL-SDR dongles and exit */
    int airspy_config_error; /* Invalid INI airspy_serial; cleared only by a valid serial override. */
    /* 1 when the running Airspy refused the gain or bias tee @c airspy names (Signal search putting the session's back),
       so what it runs is not known to be that: until a write of the controls or an open succeeds, a config counts them as
       changed (issue #1174). Decoder thread only, never saved. */
    int airspy_controls_unconfirmed;
    /* The nonzero correction the running SoapySDR device was asked for by its open or by a config, while no answer is
       known; 0 for none. A device without frequency correction refuses it, which puts rtlsdr_ppm_error back to 0
       (dsd_opts_note_soapy_ppm_asked(), issue #1174). Decoder thread only, never saved. */
    int soapy_ppm_awaited;
    char soapy_profile[32];
    char soapy_stream_format[16];
    char soapy_antenna[64];
    char soapy_clock[64];
    char soapy_settings[1024];
    char soapy_gains[512];
    char audio_in_dev[2048]; //increase size for super long directory/file names
    /* The radio input spec a switch to a PCM input replaced in audio_in_dev, so Input > Switch source > RTL-SDR goes back
       to that backend (runtime only, never saved; issue #634). */
    char radio_in_dev[2048];
    char iq_capture_path[2048];
    char iq_replay_path[2048];
    char mbe_out_path[2048]; //1024
    char dsp_out_file[2048];
};

enum DSD_ATTR_PACKED {
    DSD_IQ_REPLAY_RATE_FAST = 0,
    DSD_IQ_REPLAY_RATE_REALTIME = 1,
};

/** Where dsd_opts::rtl_dsp_bw_khz came from (dsd_opts::rtl_dsp_bw_source). */
enum dsd_rtl_dsp_bw_source {
    DSD_RTL_DSP_BW_SOURCE_DEFAULT = 0,  ///< the built-in default: nothing set it
    DSD_RTL_DSP_BW_SOURCE_EXPLICIT = 1, ///< asked for: an input spec's field, INI rtl_bw_khz, a menu or API set
    DSD_RTL_DSP_BW_SOURCE_PRESET = 2,   ///< a decode mode's preset (-fT, -fe, -fp ...)
};

/** Set the requested RTL DSP bandwidth and where it came from, together. */
static inline void
dsd_opts_set_rtl_dsp_bw(dsd_opts* opts, int khz, int source) {
    if (!opts) {
        return;
    }
    opts->rtl_dsp_bw_khz = khz;
    opts->rtl_dsp_bw_source = source;
}

/**
 * @brief A radio input's monitor gain as the decoder runs it: 0..3 (the sample multiplier dsd_symbol.c applies), and
 * any other value read from an input spec, a config or a request as the default 1, the rule the local RTL setup and the
 * menu always applied. Every place that stores dsd_opts::rtl_volume_multiplier takes it through this.
 */
static inline int
dsd_opts_rtl_volume_multiplier_or_default(int multiplier) {
    return (multiplier < 0 || multiplier > 3) ? 1 : multiplier;
}

enum DSD_ATTR_PACKED {
    DSD_OPTS_INPUT_UPSAMPLE_STAGING_CAP =
        (int)(sizeof(((dsd_opts*)0)->input_upsample_buf) / sizeof(((dsd_opts*)0)->input_upsample_buf[0])),
};

/** @brief Return 1 when any digital frame decoder is enabled. */
static inline int
dsd_opts_has_digital_decode_mode(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return opts->frame_p25p1 == 1 || opts->frame_p25p2 == 1 || opts->frame_provoice == 1 || opts->frame_dmr == 1
           || opts->frame_nxdn48 == 1 || opts->frame_nxdn96 == 1 || opts->frame_x2tdma == 1 || opts->frame_ysf == 1
           || opts->frame_dstar == 1 || opts->frame_dpmr == 1 || opts->frame_m17 == 1 || opts->frame_tetra == 1;
}

/** @brief Number of digital frame decoders enabled (the flags dsd_opts_has_digital_decode_mode() reads). */
static inline int
dsd_opts_digital_decoder_count(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->frame_p25p1 == 1) + (opts->frame_p25p2 == 1) + (opts->frame_provoice == 1) + (opts->frame_dmr == 1)
           + (opts->frame_nxdn48 == 1) + (opts->frame_nxdn96 == 1) + (opts->frame_x2tdma == 1) + (opts->frame_ysf == 1)
           + (opts->frame_dstar == 1) + (opts->frame_dpmr == 1) + (opts->frame_m17 == 1) + (opts->frame_tetra == 1);
}

/**
 * @brief Return 1 for an M17-only session (`-fz`): M17 the one digital decoder enabled.
 *
 * Behaviour written for an M17 session (a TCP audio connect or reconnect that retries until its server answers) keys
 * on this, not on dsd_opts::frame_m17, which Auto also sets beside every other decoder.
 */
static inline int
dsd_m17_only_session(const dsd_opts* opts) {
    return (opts && opts->frame_m17 == 1 && dsd_opts_digital_decoder_count(opts) == 1) ? 1 : 0;
}

/**
 * @brief The modulation the `mod_*` flags select: 0 C4FM, 1 QPSK, 2 GFSK.
 *
 * Same encoding as @c dsd_state::rf_mod and @c DSD_APP_CMD_MOD_SET's payload, so
 * a control's request and its readback are the same number.
 *
 * One copy of the mapping because two readers already need it -- the reading a
 * segmented control binds to, and the skip test that decides whether a request
 * is a no-op -- and if those two disagree the control shows one modulation while
 * the engine drops the tap that would resynchronise them.
 *
 * More than one flag set is not a modulation: `-ma` and `demod = auto` turn all
 * three on to mean "let the hunt choose", and the demodulator starts that on
 * C4FM. Reporting the first flag found would answer QPSK for a session running
 * as C4FM.
 */
static inline int
dsd_modulation_from_flags(int c4fm, int qpsk, int gfsk) {
    const int selected = (c4fm != 0) + (qpsk != 0) + (gfsk != 0);
    if (selected != 1) {
        return 0;
    }
    return qpsk != 0 ? 1 : (gfsk != 0 ? 2 : 0);
}

/** @brief Configured modulation; ambiguous/absent flags select the C4FM starting path. */
static inline int
dsd_opts_modulation(const dsd_opts* opts) {
    return opts ? dsd_modulation_from_flags(opts->mod_c4fm, opts->mod_qpsk, opts->mod_gfsk) : 0;
}

/**
 * @brief Set Relaxed CRC (-F) as one setting: on clears aggressive_framesync (P25 Phase 2, DMR data, M17 and the
 * other CRC gates that read it) and sets dmr_crc_relaxed_default (DMR's relaxed control heartbeat and data gates);
 * off does the reverse. -F, --strict-crc, the menu toggle and a scan row's -F or --strict-crc all set it through here,
 * so the two fields never disagree.
 */
static inline void
dsd_opts_set_relaxed_crc(dsd_opts* opts, int on) {
    if (!opts) {
        return;
    }
    opts->aggressive_framesync = (short)(on ? 0 : 1);
    opts->dmr_crc_relaxed_default = (uint8_t)(on ? 1U : 0U);
}

/** @brief Return 1 when Relaxed CRC is on: either field relaxing a gate counts, so a pair set apart from
 * dsd_opts_set_relaxed_crc() reads as on and turning it off clears both. */
static inline int
dsd_opts_relaxed_crc(const dsd_opts* opts) {
    return opts && (opts->aggressive_framesync == 0 || opts->dmr_crc_relaxed_default != 0);
}

/** @brief Return 1 when an enabled 4800-symbol four-level mode uses the 12.5 kHz channel profile. */
static inline int
dsd_opts_uses_wide_4800_profile(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return opts->frame_dmr == 1 || opts->frame_nxdn96 == 1 || opts->frame_ysf == 1 || opts->frame_m17 == 1;
}

/**
 * @brief Return 1 for the analog receive family (the `-fA` monitor).
 *
 * The M17 encoder shares the analog front end but is not part of the family: its channel filter, demodulator and
 * de-emphasis stay on the fixed WIDE/FM path whatever the analog settings say (dsd_opts_runs_m17_encoder()).
 */
static inline int
dsd_opts_is_analog_family(const dsd_opts* opts) {
    return (opts && opts->analog_only == 1 && opts->m17encoder != 1) ? 1 : 0;
}

/**
 * @brief Return 1 for the M17 stream encoder (`-fZ`), whose RTL front end is the fixed FM/WIDE monitor with de-emphasis
 * and no CQPSK, at open and through every live change (issue #625).
 *
 * `-fZ` clears analog_only and leaves the digital frame flags at their defaults, so neither says it is the encoder: the
 * front end, the symbol profile and the squelch key on this instead.
 */
static inline int
dsd_opts_runs_m17_encoder(const dsd_opts* opts) {
    return (opts && opts->m17encoder == 1) ? 1 : 0;
}

/** @brief The I/Q DC blocker's shift in the range it runs, 6..15 (6 averages over 64 samples, 15 over 32768). */
static inline int
dsd_iq_dc_shift_clamp(int shift_k) {
    return shift_k < 6 ? 6 : (shift_k > 15 ? 15 : shift_k);
}

/** @brief The I/Q DC blocker's shift in force: the one set, or the default, 11. */
static inline int
dsd_opts_iq_dc_shift(const dsd_opts* opts) {
    return (opts && opts->rtl_iq_dc_shift != 0) ? dsd_iq_dc_shift_clamp(opts->rtl_iq_dc_shift) : 11;
}

/** @brief The CQPSK timing loop gain in force: the one set, or 0.025, where the automatic gain starts. */
static inline float
dsd_opts_ted_gain(const dsd_opts* opts) {
    return (opts && opts->rtl_ted_gain > 0.0f) ? opts->rtl_ted_gain : 0.025f;
}

/** @brief Explicit channel width configured for the active analog demodulator in Hz; 0 selects its default. */
static inline int
dsd_opts_analog_width_hz(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }
    return (opts->analog_demod == DSD_ANALOG_DEMOD_AM) ? opts->analog_am_bandwidth_hz : opts->analog_nfm_bandwidth_hz;
}

/**
 * @brief Clear staged low-rate PCM input bookkeeping.
 *
 * Zeros the staged output buffer and clears its bookkeeping fields. The reusable FIR state is intentionally not touched
 * here so runtime-only targets can use this inline helper without taking a link-time dependency on `dsd-neo_dsp`.
 *
 * @param opts Decoder options containing the staged input bookkeeping.
 */
static inline void
dsd_opts_reset_input_upsample_state(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    for (int i = 0; i < DSD_OPTS_INPUT_UPSAMPLE_STAGING_CAP; i++) {
        opts->input_upsample_buf[i] = 0.0f;
    }
    opts->input_upsample_prev = 0.0f;
    opts->input_upsample_len = 0;
    opts->input_upsample_pos = 0;
    opts->input_upsample_tail_blocks = 0;
    opts->input_upsample_prev_valid = 0;
}

/**
 * @brief Note that a new PCM input stream began: a reopen, a reconnect, another device. The PCM noise squelch keys its
 * references on dsd_opts::pcm_input_generation, so it forgets what it learned from the old stream.
 *
 * @param opts Decoder options.
 */
static inline void
dsd_opts_note_pcm_stream(dsd_opts* opts) {
    if (opts) {
        opts->pcm_input_generation++;
    }
}

/**
 * @brief Reset low-rate PCM input processing state at a stream boundary.
 *
 * Clears both the staged upsample bookkeeping and the reusable FIR state so the next socket/file block cannot blend
 * samples from a previous stream, and a rigctl retune the P25 watchdog posted before it is not taken as a drop of the
 * new stream (dsd_frame_sync_forget_unflushed_retunes(), issue #834). Callers that use this helper must link against
 * `dsd-neo_dsp`.
 *
 * @param opts Decoder options containing the staged/FIR input state.
 */
static inline void
dsd_opts_reset_pcm_input_state(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    dsd_resampler_reset(&opts->input_resampler);
    dsd_opts_reset_input_upsample_state(opts);
    dsd_opts_note_pcm_stream(opts);
    dsd_frame_sync_forget_unflushed_retunes();
}

/**
 * @brief Apply a new raw PCM input sample rate to decoder options.
 *
 * Updates the stored raw rate, preserves integer staged-resampling semantics for integer >=48 kHz ratios, and clears
 * staged bookkeeping so the next sample block starts on the new rate. Callers that own a live FIR/polyphase state must
 * reset `input_resampler` from compiled code.
 *
 * @param opts Decoder options to update.
 * @param sample_rate_hz New raw PCM sample rate in Hz.
 */
static inline void
dsd_opts_apply_input_sample_rate(dsd_opts* opts, int sample_rate_hz) {
    if (!opts) {
        return;
    }
    if (sample_rate_hz <= 0) {
        sample_rate_hz = 48000;
    }

    if (opts->wav_sample_rate != sample_rate_hz) {
        opts->input_rate_generation++;
    }
    opts->wav_sample_rate = sample_rate_hz;
    opts->wav_interpolator = (opts->wav_decimator > 0 && opts->wav_sample_rate >= opts->wav_decimator)
                                 ? (opts->wav_sample_rate / opts->wav_decimator)
                                 : 1;
    dsd_opts_reset_input_upsample_state(opts);
}

/**
 * @brief Discard any staged config-file sample rate override.
 *
 * Explicit CLI input-path or sample-rate selection should invalidate a
 * previously staged config-file rate so later raw/headerless file opens follow
 * the CLI-selected path and rate.
 *
 * @param opts Decoder options to update.
 */
static inline void
dsd_opts_clear_staged_file_sample_rate(dsd_opts* opts) {
    if (!opts) {
        return;
    }
    opts->staged_file_sample_rate = 0;
}

/**
 * @brief Return the requested raw sample rate for file input staging/open.
 *
 * Runtime config applies may stage a file path/rate while a different backend
 * keeps running. In that case `wav_sample_rate` continues to track the live
 * backend, while `staged_file_sample_rate` preserves the requested file rate
 * for snapshot/save flows and future file opens.
 *
 * @param opts Decoder options (may be NULL).
 * @return Requested raw file sample rate in Hz, defaulting to 48000.
 */
static inline int
dsd_opts_requested_file_sample_rate(const dsd_opts* opts) {
    if (!opts) {
        return 48000;
    }
    if (opts->staged_file_sample_rate > 0) {
        return opts->staged_file_sample_rate;
    }
    if (opts->wav_sample_rate > 0) {
        return opts->wav_sample_rate;
    }
    return 48000;
}

static inline int
dsd_opts_audio_dev_is_exact_or_prefixed(const char* dev, const char* exact, const char* prefixed) {
    if (!dev || !exact || !prefixed) {
        return 0;
    }
    return strcmp(dev, exact) == 0 || strncmp(dev, prefixed, strlen(prefixed)) == 0;
}

static inline int
dsd_opts_audio_in_dev_is_pulse_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "pulse", "pulse:");
}

static inline int
dsd_opts_audio_in_dev_is_rtl_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "rtl", "rtl:");
}

static inline int
dsd_opts_audio_in_dev_is_rtltcp_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "rtltcp", "rtltcp:");
}

static inline int
dsd_opts_audio_in_dev_is_airspy_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "airspy", "airspy:");
}

static inline int
dsd_opts_audio_in_dev_is_soapy_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "soapy", "soapy:");
}

/** Note the correction a SoapySDR input is about to be asked for (dsd_opts::soapy_ppm_awaited): none on any other. */
static inline void
dsd_opts_note_soapy_ppm_asked(dsd_opts* opts) {
    opts->soapy_ppm_awaited = dsd_opts_audio_in_dev_is_soapy_spec(opts->audio_in_dev) ? opts->rtlsdr_ppm_error : 0;
}

/** Whether the SoapySDR device refused the correction it was asked for, which put the options back to 0, and nothing has
 *  said so yet: a save would write that 0 over the config's rtl_ppm. */
static inline int
dsd_opts_soapy_ppm_refused(const dsd_opts* opts) {
    return opts->soapy_ppm_awaited != 0 && opts->rtlsdr_ppm_error == 0
           && dsd_opts_audio_in_dev_is_soapy_spec(opts->audio_in_dev);
}

static inline int
dsd_opts_audio_in_dev_is_iqreplay_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "iqreplay", "iqreplay:");
}

/** Whether `--iq-replay` takes a path of @p path_len bytes: its `iqreplay:<path>` spec fits dsd_opts::audio_in_dev. */
static inline int
dsd_opts_iqreplay_path_fits(size_t path_len) {
    return path_len < sizeof(((dsd_opts*)0)->audio_in_dev) - sizeof "iqreplay:" + 1U;
}

/** Whether @p dev names a raw I/Q stream dsd-neo receives over TCP (`iqtcp:HOST:PORT:RATE:FORMAT[:FREQ]`). */
static inline int
dsd_opts_audio_in_dev_is_iqtcp_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "iqtcp", "iqtcp:");
}

/** Whether @p dev names a raw I/Q stream dsd-neo receives over UDP (`iqudp:BIND:PORT:RATE:FORMAT[:FREQ]`). */
static inline int
dsd_opts_audio_in_dev_is_iqudp_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "iqudp", "iqudp:");
}

/** Whether @p dev names a raw I/Q stream of either kind (`iqtcp:` or `iqudp:`). */
static inline int
dsd_opts_audio_in_dev_is_iq_stream_spec(const char* dev) {
    return dsd_opts_audio_in_dev_is_iqtcp_spec(dev) || dsd_opts_audio_in_dev_is_iqudp_spec(dev);
}

/** Whether @p dev names a receiver's IF output on a sound card (`ifaudio[:FREQ[:DEVICE]]`, issue #947). -i lower-cases
 *  the scheme first (dsd_input_spec_normalize_scheme()), so `IFAUDIO` and `IfAudio:...` name it too there. */
static inline int
dsd_opts_audio_in_dev_is_if_audio_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "ifaudio", "ifaudio:");
}

/**
 * @brief The kinds of fixed live stream: a live radio input whose one channel a device outside DSD-neo picks, which
 * DSD-neo receives and cannot tune (issue #947).
 *
 * Every rule that is about such an input being a fixed, untunable channel asks for the kind through
 * dsd_opts_audio_in_dev_fixed_stream_kind() or dsd_opts_input_is_fixed_stream(), and names it through
 * dsd_fixed_stream_words_of(). What belongs to one kind alone (the I/Q stream's network endpoint, its reconnects, its
 * rate check) asks that kind's own predicate.
 */
typedef enum dsd_fixed_stream_kind {
    DSD_FIXED_STREAM_NONE = 0,     /**< Not a fixed live stream. */
    DSD_FIXED_STREAM_IQ = 1,       /**< A raw I/Q stream another program sends (`iqtcp:` / `iqudp:`, issue #743). */
    DSD_FIXED_STREAM_IF_AUDIO = 2, /**< A receiver's IF output on a sound card (`ifaudio:`, issue #947). */
} dsd_fixed_stream_kind;

/** The fixed live stream @p dev names (dsd_fixed_stream_kind), DSD_FIXED_STREAM_NONE for any other input or NULL. */
static inline dsd_fixed_stream_kind
dsd_opts_audio_in_dev_fixed_stream_kind(const char* dev) {
    if (dsd_opts_audio_in_dev_is_iq_stream_spec(dev)) {
        return DSD_FIXED_STREAM_IQ;
    }
    return dsd_opts_audio_in_dev_is_if_audio_spec(dev) ? DSD_FIXED_STREAM_IF_AUDIO : DSD_FIXED_STREAM_NONE;
}

/** Whether @p dev names a fixed live stream (dsd_fixed_stream_kind): a raw I/Q stream (`iqtcp:` / `iqudp:`) or a
 *  receiver's IF audio (`ifaudio:`). */
static inline int
dsd_opts_audio_in_dev_is_fixed_stream_spec(const char* dev) {
    return dsd_opts_audio_in_dev_fixed_stream_kind(dev) != DSD_FIXED_STREAM_NONE ? 1 : 0;
}

/**
 * @brief The words user-facing messages name a fixed live stream with (dsd_fixed_stream_words_of()), so every refusal
 * reads the same for one kind and names the input it refuses.
 */
typedef struct dsd_fixed_stream_words {
    const char* name;          /**< The input by its kind, mid-sentence: "I/Q stream". */
    const char* a_name;        /**< With its article: "an I/Q stream". */
    const char* a_input;       /**< As an input: "an I/Q stream input". */
    const char* picker;        /**< Who picks its channel and runs its radio: "the sending program". */
    const char* channel;       /**< The one channel it decodes: "the channel the sending program streams". */
    const char* cannot_retune; /**< A tune's refusal, a whole sentence: "An I/Q stream cannot retune: change the
                                    channel in the sending program." */
    const char* no_tuner;      /**< A tuner control's refusal, a whole sentence: "An I/Q stream has no tuner controls:
                                    adjust the radio in the sending program." */
    const char* tuner_advice;  /**< Where its tuner is set: "adjust the radio in the sending program". */
    const char* freq_key;      /**< The [input] key that gives its receiver frequency: "iq_freq". */
    const char* record_advice; /**< Where it is recorded: "record it in the sending program instead". */
    const char* record_hint;   /**< What replays such a recording: "an SDR++ baseband WAV plays back with
                                    --iq-replay". */
    const char* restarts;      /**< What a restart at a new rate does to it: "the stream reconnects". */
    const char* restarted;     /**< The same, done: "reconnected". */
} dsd_fixed_stream_words;

/**
 * @brief The words for the fixed live stream @p kind (dsd_fixed_stream_words); never NULL.
 *
 * Callers ask it of a fixed live stream. Any other kind, DSD_FIXED_STREAM_NONE included, reads the I/Q stream's. An IF
 * audio input's words point at the receiver, whose own controls pick and tune its channel.
 */
static inline const dsd_fixed_stream_words*
dsd_fixed_stream_words_of(dsd_fixed_stream_kind kind) {
    static const dsd_fixed_stream_words k_if_audio = {
        "IF audio input",
        "an IF audio input",
        "an IF audio input",
        "the receiver",
        "the channel the receiver is tuned to",
        "An IF audio input cannot retune: tune the channel on the receiver.",
        "An IF audio input has no tuner controls: adjust the receiver itself.",
        "adjust the receiver itself",
        "if_freq",
        "record the receiver's IF output as a WAV instead",
        "it plays back with --iq-replay FILE --iq-replay-if",
        "the input reopens",
        "reopened",
    };
    if (kind == DSD_FIXED_STREAM_IF_AUDIO) {
        return &k_if_audio;
    }
    static const dsd_fixed_stream_words k_iq = {
        "I/Q stream",
        "an I/Q stream",
        "an I/Q stream input",
        "the sending program",
        "the channel the sending program streams",
        "An I/Q stream cannot retune: change the channel in the sending program.",
        "An I/Q stream has no tuner controls: adjust the radio in the sending program.",
        "adjust the radio in the sending program",
        "iq_freq",
        "record it in the sending program instead",
        "an SDR++ baseband WAV plays back with --iq-replay",
        "the stream reconnects",
        "reconnected",
    };
    return &k_iq;
}

static inline int
dsd_opts_audio_in_dev_is_tcp_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "tcp", "tcp:");
}

static inline int
dsd_opts_audio_in_dev_is_udp_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "udp", "udp:");
}

static inline int
dsd_opts_audio_in_dev_is_m17udp_spec(const char* dev) {
    return dsd_opts_audio_dev_is_exact_or_prefixed(dev, "m17udp", "m17udp:");
}

/**
 * Whether @p dev names a symbol capture file, as openAudioInDevice() dispatches a file (dsd_audio_path_input_kind()): the
 * last '.' of the whole name starts ".bin" (dibits), ".raw" or ".sym" (float symbols).
 */
static inline int
dsd_opts_audio_in_dev_is_symbol_capture(const char* dev) {
    const char* extension = dev ? strrchr(dev, '.') : NULL;
    return (extension
            && (strncmp(extension, ".bin", 4) == 0 || strncmp(extension, ".raw", 4) == 0
                || strncmp(extension, ".sym", 4) == 0))
               ? 1
               : 0;
}

/** Whether the session decodes only the 6.25 kHz modes (NXDN48, dPMR): nothing wider, analog included. */
static inline int
dsd_opts_decodes_narrow_only(const dsd_opts* opts) {
    return (opts->frame_nxdn48 || opts->frame_dpmr) && !opts->analog_only && !opts->frame_dmr && !opts->frame_p25p1
           && !opts->frame_p25p2 && !opts->frame_nxdn96 && !opts->frame_ysf && !opts->frame_dstar && !opts->frame_x2tdma
           && !opts->frame_m17 && !opts->frame_provoice;
}

/** Whether @p dev names a radio input: an RTL-SDR, rtl_tcp, Airspy, SoapySDR, I/Q replay or fixed live stream spec. */
static inline int
dsd_opts_audio_in_dev_is_radio_spec(const char* dev) {
    return dsd_opts_audio_in_dev_is_rtl_spec(dev) || dsd_opts_audio_in_dev_is_rtltcp_spec(dev)
           || dsd_opts_audio_in_dev_is_airspy_spec(dev) || dsd_opts_audio_in_dev_is_soapy_spec(dev)
           || dsd_opts_audio_in_dev_is_iqreplay_spec(dev) || dsd_opts_audio_in_dev_is_fixed_stream_spec(dev);
}

/**
 * @brief Compute samples-per-symbol for a given symbol rate and sample rate.
 *
 * Dynamically computes SPS based on the actual demodulator output sample rate.
 * When demod_rate_hz is provided (>0), it takes precedence over rtl_dsp_bw_khz
 * to correctly handle cases where a resampler changes the effective rate.
 *
 * @param opts Decoder options containing rtl_dsp_bw_khz fallback (may be NULL).
 * @param sym_rate_hz Symbol rate in Hz (e.g., 4800 for P25P1, 6000 for P25P2).
 * @param demod_rate_hz Actual demodulator output rate in Hz (0 to use rtl_dsp_bw_khz).
 * @return Computed samples per symbol, clamped to [2, 64].
 */
static inline int
dsd_opts_compute_sps_rate(const dsd_opts* opts, int sym_rate_hz, int demod_rate_hz) {
    int fs_hz = 48000; /* default fallback */
    if (demod_rate_hz > 0) {
        fs_hz = demod_rate_hz;
    } else if (opts && opts->rtl_dsp_bw_khz > 0) {
        fs_hz = opts->rtl_dsp_bw_khz * 1000;
    }
    int sps = (fs_hz + (sym_rate_hz / 2)) / sym_rate_hz; /* round(fs/sym_rate) */
    if (sps < 2) {
        sps = 2;
    } else if (sps > 64) {
        sps = 64;
    }
    return sps;
}

/**
 * @brief Return the integer upsample factor used for common sub-48 kHz PCM inputs.
 *
 * PCM file/socket decode paths expect approximately 48 kHz discriminator
 * audio. When a non-RTL PCM source is an integer divisor of 48 kHz, the sample
 * reader stages FIR/polyphase-resampled output up to 48 kHz before symbol
 * timing consumes it. The factor must fit within the fixed staging buffer used
 * by the low-rate PCM ingest path; unsupported factors fall back to 1 so
 * timing remains aligned with the raw input rate.
 *
 * @param opts Decoder options containing the configured PCM input sample rate.
 * @return Integer factor to reach 48 kHz, or 1 when no simple upsampling applies.
 */
static inline int
dsd_opts_input_upsample_factor(const dsd_opts* opts) {
    if (!opts || opts->wav_sample_rate <= 0 || opts->wav_sample_rate >= 48000) {
        return 1;
    }
    if ((48000 % opts->wav_sample_rate) != 0) {
        return 1;
    }
    int factor = 48000 / opts->wav_sample_rate;
    if (factor > DSD_OPTS_INPUT_UPSAMPLE_STAGING_CAP) {
        return 1;
    }
    return factor;
}

/**
 * @brief Return 1 when a tuner sits behind this session, 0 otherwise.
 *
 * The question every surface that renders a tuner reading has to ask first. On a WAV,
 * stdin, UDP, TCP or symbol-file session the centre frequency, gain, squelch and PPM are
 * options the front end never applied, and rendering them puts plausible readings on
 * screen for a run that has no radio; the RTL stream state is process-global and outlives
 * its session, so the readings themselves cannot be trusted to say so. The input type is
 * re-parsed per session and can, which is why it is the authority.
 *
 * One predicate rather than an open-coded comparison per call site: the moment a second
 * RTL-family input type appears, whichever site is updated first would otherwise start
 * disagreeing with the others about whether the same session has a tuner.
 *
 * It reads the input the options name, which MBE playback leaves in place without opening it: a frontend asks through
 * <dsd-neo/app_control/input_view.h>, which gives a session that plays files no radio.
 *
 * @param opts Decoder options containing the configured input source.
 * @return 1 for RTL-family input, 0 for everything else and for NULL.
 */
static inline int
dsd_opts_input_is_radio(const dsd_opts* opts) {
    return (opts != NULL && opts->audio_in_type == AUDIO_IN_RTL) ? 1 : 0;
}

/**
 * @brief Return the frequency in Hz the receiver is tuned to, as every frontend reads it; 0 when there is none to show.
 *
 * During an I/Q replay it is the centre the samples being decoded were captured on (`iq_replay_center_freq`), which
 * follows the capture's recorded RETUNEs (issue #575). `rtlsdr_center_freq` keeps the capture's opening centre then:
 * the replay defers every live retune before the field is written, and the trunking paths read it as the control or
 * current channel, so moving it would change how a replay decodes. Otherwise it is `rtlsdr_center_freq`, the centre
 * DSD-neo tuned the radio to; on a raw I/Q stream the receiver frequency its spec names (FREQ), or 0 when it names
 * none, which the engine puts there when the stream starts (issue #743).
 *
 * Off a radio input it is 0, rigctl on an audio input included: `rtlsdr_center_freq` holds a made-up 850 MHz default
 * until DSD-neo tunes the peer (initOpts()), the legacy rigctl `-Y` scan never writes it, and a frequency changed on the
 * peer itself is invisible here.
 *
 * @param opts Decoder options (may be NULL).
 * @return The tuned frequency in Hz; 0 off a radio input and for NULL.
 */
static inline uint32_t
dsd_opts_tuned_freq_hz(const dsd_opts* opts) {
    if (!dsd_opts_input_is_radio(opts)) {
        return 0U;
    }
    return opts->iq_replay_center_freq != 0U ? opts->iq_replay_center_freq : opts->rtlsdr_center_freq;
}

/**
 * @brief Whether @p center_hz is a centre dsd_opts_note_iq_replay_center() would adopt: a centre, and not the one held.
 *
 * The per-sample readers ask this before they call dsd_frame_sync_note_replay_center(), so a sample on the centre
 * already held costs one compare and no call.
 *
 * @param opts Decoder options (may be NULL).
 * @param center_hz Capture centre in Hz of the sample just read; 0 for none.
 * @return 1 when the centre would be adopted, 0 otherwise.
 */
static inline int
dsd_opts_iq_replay_center_is_new(const dsd_opts* opts, uint32_t center_hz) {
    return opts != NULL && center_hz != 0U && opts->iq_replay_center_freq != center_hz;
}

/**
 * @brief Note the centre the I/Q replay sample the decoder just read was captured on, for dsd_opts_tuned_freq_hz().
 *
 * Every read path that runs the decode clock on a replay sample calls it, on the decoder thread (issue #575): the
 * symbol cache's readers with the cached batch's centre, the one-sample readers with the centre
 * dsd_rtl_stream_metrics_hook_replay_advance_decode_clock() reported. A centre of 0 (a live read, or no batch) leaves
 * the reading as it was. Read paths call it through dsd_frame_sync_note_replay_center(), which ends the reception
 * across a centre this adopts (a retune the capture recorded) before the sample is returned.
 *
 * @param opts Decoder options (may be NULL).
 * @param center_hz Capture centre in Hz of the sample just read; 0 for none.
 * @return 1 when the decoder adopted a new centre over another one (a recorded retune), 0 otherwise: no centre, the
 *         same one, or the stream's first.
 */
static inline int
dsd_opts_note_iq_replay_center(dsd_opts* opts, uint32_t center_hz) {
    if (!dsd_opts_iq_replay_center_is_new(opts, center_hz)) {
        return 0;
    }
    const int moved = opts->iq_replay_center_freq != 0U;
    opts->iq_replay_center_freq = center_hz;
    return moved;
}

/**
 * @brief Forget the I/Q replay centre when the stream that set it stops (issue #575).
 *
 * @param opts Decoder options (may be NULL).
 */
static inline void
dsd_opts_forget_iq_replay_center(dsd_opts* opts) {
    if (opts != NULL) {
        opts->iq_replay_center_freq = 0U;
    }
}

/**
 * @brief Return 1 while the input in force is an I/Q replay (`--iq-replay`), 0 otherwise.
 *
 * A replay plays the tuning its capture recorded and defers every other retune unseen, so app-control refuses manual
 * tunes and the tuner release during one (issue #575). It reads the input type and device string the session runs,
 * never `iq_replay_active`, which an input switch does not clear and the RTL stream sets in its own copy of the
 * options.
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for an RTL-family input whose device is an `iqreplay` spec; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_input_is_iq_replay(const dsd_opts* opts) {
    return (dsd_opts_input_is_radio(opts) && dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev)) ? 1 : 0;
}

/**
 * @brief Return 1 while the input in force is a raw I/Q stream another program sends (`iqtcp:` / `iqudp:`), 0
 * otherwise.
 *
 * Like dsd_opts_input_is_iq_replay(), it reads the input type and device string the session runs.
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for an RTL-family input whose device is an `iqtcp` or `iqudp` spec; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_input_is_iq_stream(const dsd_opts* opts) {
    return (dsd_opts_input_is_radio(opts)
            && (dsd_opts_audio_in_dev_is_iqtcp_spec(opts->audio_in_dev)
                || dsd_opts_audio_in_dev_is_iqudp_spec(opts->audio_in_dev)))
               ? 1
               : 0;
}

/**
 * @brief Return 1 while the input in force is a fixed live stream (dsd_fixed_stream_kind), 0 otherwise: a live radio
 * input whose one channel a device outside DSD-neo picks. The raw I/Q stream (dsd_opts_input_is_iq_stream()) and a
 * receiver's IF audio (dsd_opts_input_is_if_audio()).
 *
 * The question for every rule about the input being a fixed channel DSD-neo cannot tune: the refusals of trunking,
 * scanning, tunes and tuner controls, and the re-plan of its fixed source rate. Like dsd_opts_input_is_iq_stream(), it
 * reads the input type and device string the session runs.
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for an RTL-family input whose device names a fixed live stream; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_input_is_fixed_stream(const dsd_opts* opts) {
    return (dsd_opts_input_is_radio(opts) && dsd_opts_audio_in_dev_is_fixed_stream_spec(opts->audio_in_dev)) ? 1 : 0;
}

/**
 * @brief Return 1 while the input in force is a receiver's IF output on a sound card (`ifaudio:`, issue #947), 0
 * otherwise. Like dsd_opts_input_is_iq_stream(), it reads the input type and device string the session runs.
 */
static inline int
dsd_opts_input_is_if_audio(const dsd_opts* opts) {
    return (dsd_opts_input_is_radio(opts) && dsd_opts_audio_in_dev_is_if_audio_spec(opts->audio_in_dev)) ? 1 : 0;
}

/**
 * @brief Whether the device @p dev names has no `[input]` form in the config: an I/Q replay (`iqreplay:`, issue #743).
 * A session on one saves the `[input]` of the config it loaded (dsd_user_config_retained_input()), never the device as
 * a file input. A receiver's IF audio input has its own `[input]` form (source = "ifaudio", issue #947).
 */
static inline int
dsd_opts_audio_in_dev_saves_loaded_input(const char* dev) {
    return dsd_opts_audio_in_dev_is_iqreplay_spec(dev);
}

/**
 * @brief Return 1 while the session runs an input with no `[input]` form (dsd_opts_audio_in_dev_saves_loaded_input()):
 * an I/Q replay in force.
 */
static inline int
dsd_opts_input_saves_loaded_input(const dsd_opts* opts) {
    return dsd_opts_input_is_iq_replay(opts);
}

/**
 * @brief The words that name the fixed live stream @p opts runs in a message (dsd_fixed_stream_words_of()); never NULL.
 *
 * @param opts Decoder options (may be NULL, which reads as no fixed live stream).
 */
static inline const dsd_fixed_stream_words*
dsd_opts_fixed_stream_words(const dsd_opts* opts) {
    return dsd_fixed_stream_words_of(dsd_opts_audio_in_dev_fixed_stream_kind(opts ? opts->audio_in_dev : NULL));
}

/**
 * @brief Return 1 while the decoder input in force is a live radio or network source, 0 otherwise.
 *
 * Live: an RTL-family input (RTL-SDR, rtl_tcp, SoapySDR, Airspy, a raw I/Q stream) other than an I/Q replay, and
 * PulseAudio, UDP and TCP PCM. Not live: WAV/audio files, stdin (a pipe that may as well be a file), symbol captures,
 * the null input, an I/Q replay (dsd_opts_input_is_iq_replay()) and --playfiles. Like the other input predicates it
 * reads the input type and device string the session runs, so a running switch to a file or a replay counts at once.
 * What a heard call proves is kept only from live input (issue #903).
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for a live input; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_input_is_live(const dsd_opts* opts) {
    if (opts == NULL || opts->playfiles != 0) {
        return 0;
    }
    switch (opts->audio_in_type) {
        case AUDIO_IN_RTL: return dsd_opts_input_is_iq_replay(opts) ? 0 : 1;
        case AUDIO_IN_PULSE:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP: return 1;
        default: return 0;
    }
}

/**
 * @brief Return 1 when the radio input in force has a tuning DSD-neo cannot change: an I/Q replay or a fixed live
 * stream (dsd_opts_input_is_fixed_stream(), an I/Q stream).
 *
 * A replay plays the tuning its capture recorded, and the device outside DSD-neo that feeds a fixed live stream (the
 * program that sends an I/Q stream) picks its channel. Neither has a tuner DSD-neo can move, set the gain or PPM of,
 * or release.
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for an I/Q replay or fixed live stream input; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_input_has_fixed_tuning(const dsd_opts* opts) {
    return (dsd_opts_input_is_iq_replay(opts) || dsd_opts_input_is_fixed_stream(opts)) ? 1 : 0;
}

/**
 * @brief Return 1 when DSD-neo itself moves the receiver that feeds it: a radio input whose tuning is not fixed.
 *
 * The question for the tuner and device controls (gain, PPM, bias tee, device) and for anything that measures RF while
 * it moves the receiver (signal search, scan skip-silent, the spectrum's go-to and tap).
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for an RTL-SDR, rtl_tcp, SoapySDR or Airspy input; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_radio_can_tune(const dsd_opts* opts) {
    return (dsd_opts_input_is_radio(opts) && !dsd_opts_input_has_fixed_tuning(opts)) ? 1 : 0;
}

/**
 * @brief Return 1 when something moves what this session hears: the radio on a radio input, else a rigctl peer.
 *
 * The question for trunk following, `-Y`, trunk scan, channel cycling, the return to the control channel, manual tunes,
 * the control-channel hunt and TETRA following. On a radio input the radio answers (dsd_opts_radio_can_tune()): a rigctl
 * peer beside an I/Q replay or stream would move a receiver the session does not hear. Off one, a rigctl peer behind
 * the audio answers, and the caller says whether it can: each site keeps the peer test it has always asked (`use_rigctl`
 * configured, or a live connection).
 *
 * @param opts Decoder options (may be NULL).
 * @param peer_can_tune Nonzero when the caller's rigctl peer can tune; read only off a radio input.
 * @return 1 when a tune can move what the session hears; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_session_can_tune(const dsd_opts* opts, int peer_can_tune) {
    if (opts == NULL) {
        return 0;
    }
    if (dsd_opts_input_is_radio(opts)) {
        return dsd_opts_radio_can_tune(opts);
    }
    return peer_can_tune ? 1 : 0;
}

/**
 * @brief Return 1 when the source sets the input sample rate: an I/Q replay or a fixed live stream
 * (dsd_opts_input_is_fixed_stream(), an I/Q stream).
 *
 * No device can be asked for another rate, so a mode or DSP-bandwidth change re-plans the chain from the source's rate.
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 for an I/Q replay or fixed live stream input; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_input_rate_is_fixed(const dsd_opts* opts) {
    return (dsd_opts_input_is_iq_replay(opts) || dsd_opts_input_is_fixed_stream(opts)) ? 1 : 0;
}

/**
 * @brief Return 1 while the receiver is on a voice channel a trunking grant sent it to, 0 otherwise.
 *
 * A trunking receiver's tune of a grant sets `trunk_is_tuned` together with the voice-channel frequencies
 * `trunk_vc_freq[]` and `p25_vc_freq[]` (dsd_engine_update_vc_tune_state(), the P25 SM's own commit), and the return to
 * the control channel clears it. Without trunking nothing is followed: every DMR grant writes `trunk_vc_freq[]` for
 * display while the receiver stays put, and Hytera XPT site status raises `trunk_is_tuned` on the rest channel. So a
 * call observation whose message carries no frequency of its own (a DMR voice LC, an NXDN VCALL, a P25 Phase 1 ESS)
 * may stamp `trunk_vc_freq[]` only while this returns 1; otherwise it names another channel, not the carrier the call
 * is decoded on (issue #575). P25's own `p25_vc_freq[]` differs: without trunking only a grant naming a call active on
 * this carrier writes it, so P25 reads it either way.
 *
 * @param opts Decoder options (may be NULL).
 * @return 1 with trunking on and a voice channel tuned; 0 otherwise and for NULL.
 */
static inline int
dsd_opts_trunk_vc_followed(const dsd_opts* opts) {
    return (opts != NULL && opts->trunk_enable == 1 && opts->trunk_is_tuned == 1) ? 1 : 0;
}

/**
 * @brief Return 1 when the session's input carries PCM audio, 0 otherwise.
 *
 * Pulse, stdin, WAV/file, UDP and TCP inputs deliver audio something else already demodulated (a rigctl peer such as
 * SDR++ or GQRX, issue #621); dsd_squelch_input_kind() calls exactly these audio. An RTL-family input delivers I/Q
 * DSD-neo demodulates itself, and symbol-file and null inputs carry no audio at all.
 *
 * @param opts Decoder options containing the configured input source.
 * @return 1 for a PCM audio input, 0 for everything else and for NULL.
 */
static inline int
dsd_opts_input_is_pcm_audio(const dsd_opts* opts) {
    if (opts == NULL) {
        return 0;
    }
    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
        case AUDIO_IN_STDIN:
        case AUDIO_IN_WAV:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP: return 1;
        default: return 0;
    }
}

/**
 * @brief Return 1 while a rigctl peer is connected (-U), 0 otherwise.
 *
 * The test every rigctl request path makes before it sends: rigctl in use with a socket. Socket 0 is a socket.
 *
 * @param opts Decoder options containing the rigctl connection.
 * @return 1 with rigctl on and its socket open, 0 otherwise and for NULL.
 */
static inline int
dsd_opts_rigctl_live(const dsd_opts* opts) {
    return (opts != NULL && opts->use_rigctl == 1 && opts->rigctl_sockfd != DSD_INVALID_SOCKET) ? 1 : 0;
}

/**
 * @brief Return 1 when a connected rigctl peer demodulates what DSD-neo hears, 0 otherwise.
 *
 * On PCM audio input (dsd_opts_input_is_pcm_audio()) the audio arrives from the peer's demodulator, so the analog
 * monitor's demodulator and passband are the peer's to set (issue #526, #621). On any other input the peer, if any,
 * only follows the frequency.
 *
 * @param opts Decoder options.
 * @return 1 with a live rigctl peer on PCM audio input, 0 otherwise and for NULL.
 */
static inline int
dsd_opts_rigctl_peer_demodulates(const dsd_opts* opts) {
    return (dsd_opts_rigctl_live(opts) && dsd_opts_input_is_pcm_audio(opts)) ? 1 : 0;
}

/**
 * @brief Return the effective PCM rate seen by non-RTL PCM decode paths.
 *
 * @param opts Decoder options containing the configured PCM input sample rate.
 * @return Effective sample rate in Hz after any staged PCM input resampling.
 */
static inline int
dsd_opts_effective_input_rate(const dsd_opts* opts) {
    int sr = (opts && opts->wav_sample_rate > 0) ? opts->wav_sample_rate : 48000;
    return sr * dsd_opts_input_upsample_factor(opts);
}

/**
 * @brief Return 1 when decoder timing should follow the configured PCM input rate.
 *
 * File, stdin, and socket PCM inputs derive timing from `wav_sample_rate`
 * (plus any staged low-rate resampling). Live Pulse input and radio backends do
 * not: Pulse follows the live 48 kHz stream, while radio paths use the actual
 * demodulator output rate instead.
 *
 * @param opts Decoder options containing the configured input source.
 * @return 1 when `dsd_opts_effective_input_rate()` is meaningful for timing.
 */
static inline int
dsd_opts_source_uses_effective_input_rate(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }

    if (opts->audio_in_dev[0] != '\0') {
        if (dsd_opts_audio_in_dev_is_pulse_spec(opts->audio_in_dev)) {
            return 0;
        }
        if (dsd_opts_audio_in_dev_is_rtl_spec(opts->audio_in_dev)
            || dsd_opts_audio_in_dev_is_rtltcp_spec(opts->audio_in_dev)
            || dsd_opts_audio_in_dev_is_airspy_spec(opts->audio_in_dev)
            || dsd_opts_audio_in_dev_is_soapy_spec(opts->audio_in_dev)
            || dsd_opts_audio_in_dev_is_iqreplay_spec(opts->audio_in_dev)
            || dsd_opts_audio_in_dev_is_fixed_stream_spec(opts->audio_in_dev)
            || dsd_opts_audio_in_dev_is_m17udp_spec(opts->audio_in_dev)) {
            return 0;
        }
        return 1;
    }

    if (opts->audio_in_type == AUDIO_IN_PULSE || opts->audio_in_type == AUDIO_IN_RTL
        || opts->audio_in_type == AUDIO_IN_NULL) {
        return 0;
    }
    return 1;
}

/**
 * @brief Return the active decoder timing rate for the current non-radio input.
 *
 * Runtime config applies may temporarily leave `audio_in_dev` pointing at a
 * newly requested backend while `audio_in_type` still reflects the live input
 * that is actually feeding samples. Prefer the active input type first so live
 * Pulse/TCP/UDP/file timing stays stable during cross-backend applies; only
 * fall back to `audio_in_dev` when no active backend-specific rate is known.
 *
 * Radio backends return 0 here because callers should prefer the actual
 * demodulator output rate when it is available.
 *
 * @param opts Decoder options containing the active input backend state.
 * @return Timing rate in Hz for the active non-radio input, or 0 when the
 *         caller should provide a backend-specific rate instead.
 */
static inline int
dsd_opts_current_input_timing_rate(const dsd_opts* opts) {
    if (!opts) {
        return 0;
    }

    switch (opts->audio_in_type) {
        case AUDIO_IN_PULSE:
            if (opts->pulse_digi_rate_in > 0) {
                return opts->pulse_digi_rate_in;
            }
            return 48000;
        case AUDIO_IN_STDIN:
        case AUDIO_IN_WAV:
        case AUDIO_IN_UDP:
        case AUDIO_IN_TCP:
        /* A symbol capture's pacing and rate readout are in the configured rate too, whatever input a config apply
           has named since (issue #1027). */
        case AUDIO_IN_SYMBOL_BIN:
        case AUDIO_IN_SYMBOL_FLT: return dsd_opts_effective_input_rate(opts);
        default: break;
    }

    if (dsd_opts_audio_in_dev_is_pulse_spec(opts->audio_in_dev)) {
        return (opts->pulse_digi_rate_in > 0) ? opts->pulse_digi_rate_in : 48000;
    }
    if (dsd_opts_source_uses_effective_input_rate(opts)) {
        return dsd_opts_effective_input_rate(opts);
    }
    return 0;
}

/**
 * @brief The rate every analog sink runs at: the local raw stream, the UDP analog socket and the -6 raw WAV (issue
 * #633). The monitor's blocks are converted to it from whatever rate they run at.
 *
 * @param opts Decoder options (may be NULL).
 * @return `pulse_raw_rate_out` when set, otherwise 48000.
 */
static inline int
dsd_opts_analog_sink_rate_hz(const dsd_opts* opts) {
    return (opts && opts->pulse_raw_rate_out > 0) ? opts->pulse_raw_rate_out : 48000;
}

/**
 * @brief Compute symbol center index for a given SPS value.
 *
 * The symbol center is the optimal sample index within the symbol period
 * for slicing. Uses (sps - 1) / 2 which correctly handles both even and
 * odd SPS values (e.g., SPS=5 -> 2, SPS=8 -> 3, SPS=10 -> 4).
 *
 * @param sps Samples per symbol.
 * @return Symbol center index.
 */
static inline int
dsd_opts_symbol_center(int sps) {
    return (sps - 1) / 2;
}

static inline int
dsd_opts_frontend_active(const dsd_opts* opts) {
    return opts != NULL && opts->frontend_kind != DSD_FRONTEND_NONE;
}

static inline int
dsd_opts_frontend_is_terminal(const dsd_opts* opts) {
    return opts != NULL && opts->frontend_kind == DSD_FRONTEND_TERMINAL;
}
#endif /* DSD_NEO_INCLUDE_DSD_NEO_CORE_OPTS_H_H */
