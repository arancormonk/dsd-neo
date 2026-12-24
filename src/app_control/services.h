// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2025 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief App-control service helpers invoked by frontend command handlers.
 *
 * These helpers mutate runtime options/state in response to UI actions,
 * handling validation and any required side effects (file opens, socket
 * connects, RTL restarts, etc.). Unless noted, functions return 0 on success
 * and a negative value on invalid inputs or failures.
 */
#ifndef DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_SERVICES_H_
#define DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_SERVICES_H_

#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/audio_input_switch.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/power.h> // IWYU pragma: keep (dsd_squelch_setting in svc_rtl_set_sql_setting())
#include <dsd-neo/core/state_fwd.h>
#include <dsd-neo/core/talkgroup_policy.h>
#include <dsd-neo/engine/scan_entry.h>
#include <dsd-neo/engine/trunk_scan.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/rigctl_passband.h>
#include <stddef.h>
#include <stdint.h>
#include "next_start_check.h"

#ifdef USE_RADIO
#include <dsd-neo/runtime/input_failure.h>
#include <dsd-neo/runtime/squelch.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Toggle all encrypted-audio mute flags (P25 + DMR left/right).
 */
int svc_toggle_all_mutes(dsd_opts* opts);

/** What the recording outputs are set to (issue #708). */
typedef enum { SVC_RECORDING_OFF = 0, SVC_RECORDING_PER_CALL = 1, SVC_RECORDING_STATIC = 2 } svc_recording_mode;

typedef struct {
    int mode;                                                /* svc_recording_mode */
    char dir[sizeof(((dsd_opts*)0)->wav_out_dir)];           /* the per-call folder */
    char static_path[sizeof(((dsd_opts*)0)->wav_out_file)];  /* the static WAV; "" unless mode is STATIC */
    char raw_path[sizeof(((dsd_opts*)0)->wav_out_file_raw)]; /* the raw WAV; "" for none */
    int reopen_missing; /* the mode unchanged: open a file it is missing (WAV_START's slot, a static open's file) */
    int raw_restart;    /* the raw path unchanged: reopen it anyway (a raw open of the path it records) */
} svc_recording_target;

/** The recording outputs @p opts runs now, as a target that changes nothing. */
void svc_recording_current(const dsd_opts* opts, svc_recording_target* out);
/**
 * @brief The one transition of the recording outputs: per-call WAVs and their folder, the static WAV, the raw WAV. A
 * component @p target does not change is left alone. New outputs open first, in the target's folder; one that does not
 * open changes nothing and returns -1, naming it in @p failed (may be NULL). Then the old outputs close as their own
 * kind (per-call files published in the folder they were opened in, a static WAV as a static file) and the new ones are
 * installed; 0. Decoder thread, under the P25 SM tick guard.
 */
int svc_recording_transition(dsd_opts* opts, dsd_state* state, const svc_recording_target* target, char* failed,
                             size_t failed_size);
/**
 * @brief Enable per-call WAV capture (WAV_START) in the options' folder, creating it if needed: slot files that are open
 * stay, missing ones open; -1 (nothing changed) when one does not open. A static WAV closes as one.
 */
int svc_enable_per_call_wav(dsd_opts* opts, dsd_state* state);
/**
 * @brief Stop WAV recording (WAV_STOP): close a static WAV as one, or publish the per-call slot files and the NFM
 * call's recording. Returns 0 (also with nothing open), -1 without @p opts.
 */
int svc_stop_wav_recording(dsd_opts* opts, dsd_state* state);

/**
 * @brief Set the symbol capture output filename and open it for writing.
 */
int svc_open_symbol_out(dsd_opts* opts, dsd_state* state, const char* filename);
/*
 * Input switches (issue #634). Each opens the new input before it closes the running one (dsd_audio_switch_input()) and
 * returns a dsd_audio_input_switch_result: DSD_AUDIO_INPUT_SWITCHED (0) when the new input runs, otherwise the input
 * the session had still runs (KEPT), or a UDP input was restarted or lost on the way (RESTARTED, LOST). The caller
 * holds the P25 SM tick guard: the watchdog reads the input type and rate the switch rewrites.
 */
/**
 * @brief Why the running engine mode reads no input a switch would open (a reason for a toast), or NULL when a switch
 * may run: MBE playback, the M17 IP frame receiver and the M17 encoders read no switched input, and the M17 stream
 * encoder fixes its input rate when it starts.
 */
const char* svc_input_switch_unsupported(const dsd_opts* opts);
/**
 * @brief Why nothing can move the receiver of an input with fixed tuning (dsd_opts_input_has_fixed_tuning(), issues
 * #575, #743), as the toast every refused tune, scan or trunking start gives: "An I/Q replay cannot retune: it plays
 * the tuning it recorded." or a fixed live stream's own (dsd_fixed_stream_words::cannot_retune, "An I/Q stream cannot
 * retune: change the channel in the sending program."); NULL on any other input.
 */
const char* svc_fixed_tuning_reason(const dsd_opts* opts);
/**
 * @brief Why an input with fixed tuning takes no tuner control, gain, PPM, bias tee, device or the automatic ones
 * (issue #743), as the toast each refused control gives: "An I/Q replay has no tuner controls: it plays what was
 * recorded." or a fixed live stream's own (dsd_fixed_stream_words::no_tuner, "An I/Q stream has no tuner controls:
 * adjust the radio in the sending program."); NULL on any other input.
 */
const char* svc_fixed_tuner_reason(const dsd_opts* opts);
/** @brief 1 while the input is a playback: a WAV or raw file, or a symbol file. */
int svc_playback_running(const dsd_opts* opts);
/** @brief Open a file as `-i` opens it (dsd_audio_path_input_kind()): Input > Switch source > WAV / raw file. */
int svc_open_audio_file_in(dsd_opts* opts, dsd_state* state, const char* path);
/** @brief Open a float symbol stream (`.raw`, `.sym`). */
int svc_open_symbol_stream_in(dsd_opts* opts, dsd_state* state, const char* path);
/**
 * @brief Open a captured symbol file for playback, paced as `-i x.bin` is.
 */
int svc_open_symbol_in(dsd_opts* opts, dsd_state* state, const char* filename);
/** @brief Bind UDP audio input on @p bindaddr (NULL or "": 127.0.0.1) and @p port. */
int svc_udp_input_config(dsd_opts* opts, dsd_state* state, const char* bindaddr, int port);
/** @brief End a playback by switching to the configured Pulse input. */
int svc_stop_playback(dsd_opts* opts, dsd_state* state);
/**
 * @brief Connect to a PCM16LE audio stream over TCP, within a bound (ConnectBounded()), and switch the input to it
 * through svc_switch_input_request(). A connection that fails changes nothing (DSD_AUDIO_INPUT_KEPT). Also reached from
 * a config apply's TCP reopen, which holds the tick guard.
 */
int svc_tcp_connect_audio(dsd_opts* opts, dsd_state* state, const char* host, int port);
/**
 * @brief Run the input switch @p request asks for (dsd_audio_switch_input()), for every app-control switch. One away
 * from a receiver's IF audio input (issue #947) stops the IF input and joins its reader first, whatever the new input
 * is, once the request passes every check that needs no device (dsd_audio_switch_input_check()): a request refused
 * there keeps the IF input running (DSD_AUDIO_INPUT_KEPT). TCP audio connects before it gets here
 * (svc_tcp_connect_audio()), so a connection that fails keeps the IF input running too. A new input that does not open
 * then leaves no input (DSD_AUDIO_INPUT_LOST); choosing the IF input again reopens it. A switch that succeeds with no
 * radio stream left running behind the new input takes back a failure an earlier open reported
 * (dsd_input_failure_open_succeeded(), issue #1027). Callers hold the P25 SM tick guard.
 */
int svc_switch_input_request(dsd_opts* opts, dsd_state* state, const dsd_audio_input_request* request);
/**
 * @brief Connect to a rigctl server and enable rigctl control if successful. Both app-control rigctl connects, the '9'
 * key and the menu's host and port, go through here (issue #589); the engine's startup connection
 * (dsd_engine_setup_connect_rigctl_if_enabled()) is the first of a run, has no socket to replace, and names the peer
 * record itself.
 *
 * The new socket opens while the old one is still open and takes what the old one knew of its peer
 * (RigctlRebindPeer(): the same peer for the same host, ignoring case, and port). The old socket is then closed, sent
 * nothing, so a peer a scan changed keeps what it last set once another endpoint replaces it. The engine's legacy tune
 * cache is forgotten, and so is the frequency a scan landed the peer on, which @p state's engine scan state holds
 * (dsd_engine_rigctl_landing_forget(), issue #667 D9). A connect that fails while rigctl is on changes nothing: the
 * connection in use stays. Without one, a failure records @p host and @p port for the next attempt and leaves rigctl
 * off, the landing forgotten too. The connection is replaced under the P25 SM tick guard (the watchdog's retunes use
 * it), so a caller must not hold that guard. A peer that
 * demodulates audio input is then asked, under the same hold, for the width the session's analog monitor runs
 * (dsd_engine_rigctl_ask_session_passband(), issue #621): a new peer was asked nothing, and on the same endpoint the
 * record taken over is unconfirmed, so a restarted peer gets the request again. @p state, the decoder state where the
 * caller has one (NULL otherwise), tells a scan's request from the session's there: an untyped -Y list's is the
 * session's, a typed list's or a trunk scan's a row's.
 */
int svc_rigctl_connect(dsd_opts* opts, dsd_state* state, const char* host, int port);
/**
 * @brief The request a rigctl peer that demodulates audio input is to run now (issue #621): the demodulator and
 * passband dsd_rigctl_passband_of() gives for the options in force and the scan row whose scope is in force
 * (dsd_scan_mode_row_options(), as dsd_engine_scan_rigctl_apply_modulation() asks it). FOLLOW, FM at -B, without such
 * a peer (dsd_opts_rigctl_peer_demodulates()) or off the analog monitor. Callers take it before a change with
 * svc_rigctl_session_now() and hand that to svc_rigctl_follow_passband() after it. NULL @p opts gives FOLLOW at 0.
 */
dsd_rigctl_passband svc_rigctl_passband_now(const dsd_opts* opts, const dsd_state* state);

/** @brief A rigctl peer's side of the session at one moment (issue #621), which svc_rigctl_follow_passband() compares
 * the session after a change with. */
typedef struct {
    int peer; /**< 1 while a rigctl peer demodulates the input (dsd_opts_rigctl_peer_demodulates()); FOLLOW alone does
                   not tell it from a digital mode the peer follows. */
    dsd_rigctl_passband request; /**< svc_rigctl_passband_now(). */
} svc_rigctl_session;

/** @brief svc_rigctl_passband_now() and whether a peer demodulates the input, taken before a change. */
svc_rigctl_session svc_rigctl_session_now(const dsd_opts* opts, const dsd_state* state);
/**
 * @brief Ask a rigctl peer that demodulates audio input for the passband in force once a change made it differ from
 * @p before (svc_rigctl_session_now() from before the change; NULL reads as unknown), issue #621.
 *
 * Nothing is asked (0) without such a peer, while a scan row's scope is suspended (dsd_scan_mode_updating(): the
 * scoped dispatcher follows after the resume), or while a -Y tune or retry is staged
 * (dsd_engine_channel_scan_waiting(): the restaged tune asks for its row). Off the monitor the request is FOLLOW, FM at
 * -B (0: the peer's own passband), which a tune sends best-effort: it is asked only to undo a passband this client set
 * on the monitor before the change (dsd_rigctl_passband_sets_passband() of @p before's, with the peer there), so the
 * peer does not keep a monitor's width after a switch to a digital mode; FOLLOW before as well (a -B edit on a digital
 * session) waits for a tune. A peer the change brought (none demodulated the input before: a first rigctl connect, a
 * switch onto audio input) is asked for a width only (dsd_rigctl_passband_is_width()), as the start and a reconnect
 * ask it: -B and the peer's own passband wait for a tune, as before issue #621. With the peer there before, nothing is
 * asked when the request equals @p before's by dsd_rigctl_passband_equal(), which counts the source: entering the FM
 * monitor from a digital mode is a change even where the wire request matches. Otherwise the request goes through
 * dsd_engine_scan_rigctl_apply_modulation(), strictly: 1 when the peer took it, -1 when it refused it or its reply was
 * lost (the peer then runs either passband; the engine logs it), 0 when the peer went away. A refused FOLLOW undo is
 * the caller's to warn of; the change stands, since a tune's -B is best-effort. The rigctl I/O runs under the P25 SM
 * tick guard, whose watchdog retunes use the socket and its peer record; the guard is not re-entrant, so a caller that
 * holds it (a command that writes the policy store, a config apply) passes @p guarded 1. Decoder thread only.
 */
int svc_rigctl_follow_passband(const dsd_opts* opts, const dsd_state* state, const svc_rigctl_session* before,
                               int guarded);
/** @brief No explicit edit (svc_rigctl_follow_edit()). */
#define SVC_RIGCTL_EDIT_NONE      (-2)
/** @brief An explicit edit of -B (svc_rigctl_follow_edit()). */
#define SVC_RIGCTL_EDIT_SETMOD_BW (-1)
/**
 * @brief svc_rigctl_follow_passband() for an explicit edit of a setting (issue #621): the configured width of analog
 * kind @p edit (DSD_ANALOG_DEMOD_FM or DSD_ANALOG_DEMOD_AM, the width commands) or -B (SVC_RIGCTL_EDIT_SETMOD_BW, the
 * -B command). While the request in force reads that setting -- the kind's configured width, its AM default or the -B
 * that stands in for an unset NFM width, the peer's own passband without it; for -B, -B standing in or the peer's own
 * -- the request is asked whether or not it changed: a retry of the setting a refused transition (a switch onto the
 * monitor) left unchanged reaches the peer, and the peer's record skips a request it is confirmed to run, so an applied
 * value sends nothing. Otherwise (a row's own width shadows the edit, a configured NFM width shadows -B, a digital
 * session) only a change is asked, as svc_rigctl_follow_passband() asks it. Same returns, guard and thread rules.
 */
int svc_rigctl_follow_edit(const dsd_opts* opts, const dsd_state* state, const svc_rigctl_session* before, int edit,
                           int guarded);

// LRRP output file helpers
/**
 * @brief Enable LRRP logging to `$HOME/lrrp.txt`.
 */
int svc_lrrp_set_home(dsd_opts* opts); // ~/lrrp.txt
/**
 * @brief Enable LRRP logging to `./DSDPlus.LRRP`.
 */
int svc_lrrp_set_dsdp(dsd_opts* opts); // ./DSDPlus.LRRP
/**
 * @brief Enable LRRP logging to a user-specified file.
 */
int svc_lrrp_set_custom(dsd_opts* opts, const char* filename);
/**
 * @brief Disable LRRP logging and clear the configured output path.
 */
void svc_lrrp_disable(dsd_opts* opts);

// Misc toggles/actions
/**
 * @brief Reset both event-history rings to their initial empty state.
 */
void svc_reset_event_history(dsd_state* state);
/**
 * @brief Override Phase 2 system identifiers (WACN, SYSID, CC), clamped to valid ranges.
 */
void svc_set_p2_params(dsd_state* state, unsigned long long wacn, unsigned long long sysid, unsigned long long cc);

// Logging & file outputs
/** @brief Set the event log output path (enables logging). */
int svc_set_event_log(dsd_opts* opts, const char* path);
/** @brief Disable event logging and clear the path. */
void svc_disable_event_log(dsd_opts* opts);
/** @brief Configure static WAV output (single file, no stereo split) through svc_recording_transition(): -1 leaves
 * what records as it was; 0 has closed what recorded before (per-call files published). */
int svc_open_static_wav(dsd_opts* opts, dsd_state* state, const char* path);
/** @brief Configure RAW WAV output through svc_recording_transition(): a new path that does not open leaves the raw
 * WAV that runs; the path it records restarts it. */
int svc_open_raw_wav(dsd_opts* opts, dsd_state* state, const char* path);
/** @brief Enable DSP debug output to the given filename under ./DSP/. */
int svc_set_dsp_output_file(dsd_opts* opts, const char* filename);

// Pulse/UDP output helpers
/** @brief Move the output to the Pulse device @p index ("" for the default device): dsd_audio_switch_output_device().
 * 0 when it plays there, -1 when the device did not open (the output plays on where it did) or the name is refused. */
int svc_set_pulse_output(dsd_opts* opts, const char* index);
/** @brief Switch the input to the Pulse device @p device ("" for the default device): an input switch (above). */
int svc_set_pulse_input(dsd_opts* opts, dsd_state* state, const char* device);
/** svc_udp_output_config() result: refused while the M17 UDP/IP frame receiver runs. */
#define SVC_UDP_OUTPUT_M17_RECEIVER (-2)
/** @brief Whether the M17 UDP/IP frame receiver (-fU) is what the session runs: the engine dispatches to it when no
 * MBE playback and no M17 encoder is selected. It receives on a socket of its own (dsd_opts::m17_ip_rx_sock). */
int svc_m17_ip_receiver_runs(const dsd_opts* opts);
/** @brief Send the audio output to UDP @p host:@p port (the analog audio to port + 2): udp_audio_retarget(), then
 * the local device streams close. 0 on success; -1 when the target is refused or its sockets cannot be made, with the
 * output as it was; SVC_UDP_OUTPUT_M17_RECEIVER while the M17 UDP/IP receiver runs. */
int svc_udp_output_config(dsd_opts* opts, const dsd_state* state, const char* host, int port);

/** The save a change leaves, edited by the callback (app_next_start_change_fn, next_start_check.h). */
typedef app_next_start_change_fn svc_next_start_change_fn;

/**
 * @brief Whether a change keeps the next start one that starts (issue #671): app_check_next_start() on the decoder
 * thread's options and state.
 *
 * Asked before the change touches anything. A config apply, a channel-map or P25 band-plan import, the scanner toggle
 * and a RadioReference import each ask it (the import through rr_apply_next_start_refusal(), which frontends share).
 *
 * @return 0 when the change may go ahead; -1 when it may not, with the rule's reason in @p why.
 */
int svc_check_next_start(const dsd_opts* opts, const dsd_state* state, svc_next_start_change_fn change, const void* ctx,
                         char* why, size_t why_size);

/** An import refused by svc_check_next_start(): the reason is on the status line. */
enum { SVC_REFUSED_FOR_NEXT_START = -3 };

// Trunking & control helpers
/**
 * @brief Import a channel map CSV into runtime state.
 *
 * Refused under trunk scan, and when a trunk scan waits for the next start (svc_check_next_start(): returns
 * SVC_REFUSED_FOR_NEXT_START, with the rule on the status line).
 */
int svc_import_channel_map(dsd_opts* opts, dsd_state* state, const char* path);
/**
 * @brief Hold the loaded channel map's analog (nfm or am) rows to the DSP rate they would run at (issue #526), as an
 * import reports: each row's own width of its kind, else the configured width of its kind (the AM default included).
 *
 * The rate is the running RTL stream's, else on a live radio (an RTL-SDR, rtl_tcp, SoapySDR or Airspy input) the one
 * the configured DSP bandwidth sets (dsd_app_analog_rtl_bw_rate_hz()); an I/Q replay delivers a rate only once its
 * stream runs, and the scan start holds the rows to that one. DSD_NEO_CHANNEL_LPF=0 refuses every explicit width
 * whatever the rate, the AM default included (dsd_engine_channel_scan_refused_rows()). Returns how many rows the front
 * end would refuse, which the scanner skips at every visit; for any, @p why receives a short reason naming the first
 * one, numbered as the scan names its rows ("scan channel 3 is skipped at every visit: NFM 25 kHz does not fit the
 * 16 kHz DSP rate", or "AM 10 kHz" for an am row), which is also logged.
 */
int svc_channel_map_refused_rows(const dsd_opts* opts, const dsd_state* state, char* why, size_t why_size);
/**
 * @brief The advice for TETRA at the DSP rate the input in force runs at, when it is no multiple of 18 kHz
 * (dsd_tetra_dsp_rate_advice()).
 *
 * The rate is the running radio stream's (an I/Q replay takes it from its capture), else on a live radio (an RTL-SDR,
 * rtl_tcp, SoapySDR or Airspy input, each running at its DSP bandwidth) the one the configured DSP bandwidth sets; a
 * replay whose stream has not run yet, and PCM input, have none to judge, and get no advice.
 *
 * @param brief Nonzero for the brief text a toast holds.
 * @return 1 when advice was written to @p out, 0 when there is none, -1 on a NULL or empty buffer.
 */
int svc_tetra_rate_advice(const dsd_opts* opts, const dsd_state* state, int brief, char* out, size_t out_size);

/** Why a live group list load did or did not take the file. */
typedef enum {
    SVC_GROUP_LIST_LOADED = 0,     /**< loaded */
    SVC_GROUP_LIST_BAD_PATH,       /**< no path, or one too long to keep as the list's file */
    SVC_GROUP_LIST_NOT_FOUND,      /**< no such file */
    SVC_GROUP_LIST_UNREADABLE,     /**< the file could not be opened, or a read failed part way */
    SVC_GROUP_LIST_NO_MEMORY,      /**< a row, or the list, could not be stored */
    SVC_GROUP_LIST_NO_USABLE_ROWS, /**< data rows none of which loaded */
} svc_group_list_status;

/** What a live group list load did: its status, what the read found, and whether taking the file cleared temporary TG
 * avoids or call skips (a new list resets them). */
typedef struct {
    svc_group_list_status status;
    dsd_tg_policy_load_report rows;
    uint8_t cleared_temporary;
} svc_group_list_result;

/**
 * @brief Import a group list CSV into runtime state; a failure keeps the live list and its path.
 *
 * Refuses, changing nothing (rows, path, generations, temporary avoids and call skips), a file that cannot be read in
 * full, a row that cannot be stored, and data rows none of which loaded (an Excel CSV saved with ';'). A file with no
 * data rows at all (a header only, or no bytes) is a list emptied on purpose: it becomes the live list, empty and
 * saved to that file, as at startup. @p result (may be NULL) says what happened either way. Returns 0 when the file
 * became the live list, -1 otherwise.
 */
int svc_import_group_list(dsd_opts* opts, dsd_state* state, const char* path, svc_group_list_result* result);
/** svc_import_group_list() in two steps, for a caller that must know the file loads before it changes anything: the
 * load changes nothing (0 with a new reference in @p out to release, -1 untouched); the install makes @p loaded the
 * live list, saved to @p path, and cannot fail (dsd_tg_policy_load_group_file(), dsd_tg_policy_adopt_group_file()).
 * The load refuses what an import refuses and takes what it takes. @p result may be NULL. */
int svc_load_group_list(const dsd_opts* opts, const char* path, dsd_tg_policy_store** out,
                        svc_group_list_result* result);
void svc_install_group_list(dsd_opts* opts, dsd_state* state, const char* path, dsd_tg_policy_store* loaded);
/** Adopt a nonempty source alias CSV; failure preserves the live list and path. */
int svc_import_src_list(dsd_opts* opts, dsd_state* state, const char* path);
/**
 * @brief Import a P25 band plan CSV (IDEN table) into the live state.
 *
 * Dry-runs the file first and refuses one that yields no usable row, so a
 * mispicked CSV cannot replace the stored plan. Refused under trunk scan, where
 * band plans come per target (p25_bandplan_csv), and when a trunk scan waits for
 * the next start (svc_check_next_start()). On success the path is
 * recorded in opts->p25_bandplan_in_file and pending P25 announcements are
 * re-resolved against the newly seeded tables.
 * @return 0 on success, SVC_REFUSED_FOR_NEXT_START when the next start would refuse the plan (the rule is on the
 *         status line), -1 otherwise.
 */
int svc_import_p25_bandplan(dsd_opts* opts, dsd_state* state, const char* path);
/**
 * @brief Export the learned P25 band plan (live and, under trunk scan, parked IDEN tables) to @p path.
 * @return The number of rows written (>= 1), or -1 when there was nothing to write or the write failed.
 */
int svc_export_p25_bandplan(const dsd_opts* opts, const dsd_state* state, const char* path);
/** @brief Import keys from a decimal CSV. */
int svc_import_keys_dec(dsd_opts* opts, dsd_state* state, const char* path);
/** @brief Import keys from a hexadecimal CSV. */
int svc_import_keys_hex(dsd_opts* opts, dsd_state* state, const char* path);

/*
 * Unload counterparts. The importers all take a path and reject an empty one,
 * so a frontend whose system can deselect a CSV has no way to say "none"
 * without these; the previous file would otherwise stay live for the session.
 * Each returns 0 when the data is gone afterwards, -1 when it could not be.
 */
/** @brief Drop the runtime channel map, its LCN list and its trust bytes. */
int svc_clear_channel_map(dsd_opts* opts, dsd_state* state);
/** @brief Drop every loaded talkgroup entry, then forget the list's file; a failure keeps both. */
int svc_clear_group_list(dsd_opts* opts, dsd_state* state);
/** Clear the source alias list and its recorded path. */
int svc_clear_src_list(dsd_opts* opts, dsd_state* state);
/** @brief Drop the keyring and disarm the key loader (covers dec and hex). */
int svc_clear_keys(dsd_opts* opts, dsd_state* state);
/** @brief Set the current talkgroup hold value. */
void svc_set_tg_hold(dsd_state* state, unsigned tg);
/** @brief Set trunking hang time (seconds, clamped to >=0). */
void svc_set_hangtime(dsd_opts* opts, double seconds);
/** @brief Set rigctl setmod bandwidth (clamped to 0..25 kHz). */
void svc_set_rigctl_setmod_bw(dsd_opts* opts, int hz);
/**
 * @brief Set -B (svc_set_rigctl_setmod_bw()) and ask a rigctl peer for it while it is the passband the FM monitor asks
 * for (issue #621): on audio input with a peer that demodulates it, with no NFM width in force (the row's own or the
 * configured one), -B stands in for it, and is asked whether or not it changed (svc_rigctl_follow_edit()). Elsewhere
 * -B is stored for the next tune: a digital session, a radio input, a configured width. A peer that refuses it, or
 * whose reply is lost, gets the previous -B back, asked again the same way, best-effort, since it may run either.
 * @p guarded as svc_rigctl_follow_passband() takes it. Decoder thread only.
 *
 * @return 0 when stored, -1 when the peer refused it (why in @p why: "Rigctl setmod BW -> 12500 Hz: the rigctl peer
 * refused the passband") or without @p opts.
 */
int svc_apply_rigctl_setmod_bw(dsd_opts* opts, const dsd_state* state, int hz, int guarded, char* why, size_t why_size);
/** @brief Toggle reverse mute (mute when unmuted, unmute when muted). */
void svc_toggle_reverse_mute(dsd_opts* opts);
/** @brief Toggle P25 LCW retune helper. */
void svc_toggle_lcw_retune(dsd_opts* opts);
/** @brief Toggle little-endian DMR symbol ordering. */
void svc_toggle_dmr_le(dsd_opts* opts);
/** @brief Set slot preference (0=slot 1, 1=slot 2, 2=auto). */
void svc_set_slot_pref(dsd_opts* opts, int pref);
/** @brief Enable/disable slots using bitmask (bit0=slot1, bit1=slot2). */
void svc_set_slots_onoff(dsd_opts* opts, int mask);
/** @brief Gate trunk scan on voice: leave a signal that carries no voice. */
void svc_set_scan_voice_only(dsd_opts* opts, int on);

/** Session-wide skip-silent setting (#834); stores 0/1. The caller tells the engine through
 * dsd_scan_quiet_setting_changed(). */
void svc_set_scan_skip_silent(dsd_opts* opts, int on);
/** @brief Voice qualify window in ms (clamped to 100..600000). */
void svc_set_scan_voice_qualify_ms(dsd_opts* opts, int ms);
/** @brief Voice hold time in ms (clamped to 100..600000). */
void svc_set_scan_voice_hold_ms(dsd_opts* opts, int ms);

// Symbol profile
/**
 * @brief Make the SPS hunt and the front end agree with the decoder's timing.
 *
 * The caller has already put @c samplesPerSymbol / @c symbolCenter on the timing
 * @p profile calls for; this publishes that decision to everything downstream of
 * it. The hunt is restarted from the profile's index, because left on the
 * previous mode's it overwrites the freshly computed timing on its next pass, and
 * on an RTL front end the demodulator family and channel filter are queued to
 * match — otherwise the decoder is looking for one protocol through the filter of
 * another.
 *
 * For handlers that change the decoder in place. Ones that retune are already
 * served by the trunk tuning hook, which stages a profile with the retune, and
 * a second request from here would fight it.
 *
 * Options in force that run an analog preset (-fA, -fM) get the analog profile
 * instead, with the configured kind and width, which is what moves a digital
 * front end onto the monitor. An explicit width, or the AM default, can be
 * refused there only when a retune moved the demod rate after the caller checked
 * it: at once, which the -1 returned says, or where it lands, which
 * svc_take_monitor_request_outcome() reports. Either way the front end keeps its
 * receive profile, and the caller puts the decoder back to match.
 *
 * @return -1 when the front end refused the analog profile requested here at the
 *         rate it publishes now; 0 otherwise.
 */
int svc_publish_symbol_profile(const dsd_opts* opts, dsd_state* state, dsd_decode_mode_profile profile);

/**
 * @brief svc_publish_symbol_profile() for a caller whose change also moved the analog width the options in force run:
 * a scoped command resuming a scan row that takes the configured width (issue #526), with @p configured_before_hz the
 * configured width of the analog kind in force from before the change (-1: none). The analog monitor request keeps it,
 * as svc_publish_analog_bandwidth() does, so a refusal where the request lands puts the configured width back
 * (svc_restore_analog_width()).
 *
 * @return As svc_publish_symbol_profile().
 */
int svc_publish_symbol_profile_changing_width(const dsd_opts* opts, dsd_state* state, dsd_decode_mode_profile profile,
                                              int configured_before_hz);

/**
 * @brief svc_publish_symbol_profile_changing_width() for the kind's default a refused scan leave falls back on (issue
 * #578), with @p configured_before_hz the configured width from before that fallback, and for the mode a refused leave
 * puts back (a switch between FM and AM armed under the row, which the front end never made), with -1.
 *
 * The analog monitor request it makes carries the leave on, as one that replaces a leave's request still queued does
 * (svc_publish_analog_bandwidth()): a refusal where it lands (a retune in flight moved the rate again for the default,
 * or the rate the row left cannot filter the width of the kind put back either) is collected with
 * svc_monitor_refusal::scan_leave set, so the drain reconciles it as a refused leave, putting the configured width from
 * before the fallback back, or the kind put back on the width its monitor kept or on its default, rather than as an
 * analog entry nothing armed or a width change that left the width as it was.
 *
 * @return As svc_publish_symbol_profile().
 */
int svc_publish_symbol_profile_after_scan_leave(const dsd_opts* opts, dsd_state* state, dsd_decode_mode_profile profile,
                                                int configured_before_hz);

/**
 * @brief Ask a running RTL front end, before a decode-mode change commits, whether it takes the receive profile
 * @p mode will publish.
 *
 * Only a mode that moves the front end onto the analog family or to another analog kind (Analog, AM) can be refused (an
 * analog width the running demod rate cannot realize, for one): rtl_stream_check_analog_profile() holds the profile the
 * preset selects, with its configured width, to the running stream's rate and logs a
 * refusal with the validator's text. A caller that gets -1 leaves the decoder's mode as it was, so the decoder and the
 * front end agree about the family. The request svc_publish_symbol_profile() makes once the caller has committed is
 * held to the same rules again, at the rate the stream runs when it is made and when it lands: only a retune that
 * moves the rate in between gets it refused there, logged, with the front end kept on its receive profile rather than
 * running the width without its channel filter; the decoder then goes back to the mode it had
 * (svc_publish_symbol_profile(), svc_take_monitor_request_outcome()).
 *
 * @return 0 when the front end would take it, or when @p mode publishes no analog profile here (a digital mode, the
 *         M17 encoder, no running RTL stream, or a scope update that defers the publish); -1 when it would refuse it.
 */
int svc_check_mode_receive_profile(const dsd_opts* opts, const dsd_state* state, dsdneoUserDecodeMode mode);
/** svc_check_mode_receive_profile() with the configured widths @p nfm_hz and @p am_hz the change keeps, in place of the
 *  ones in force: for a check made before a scan leave puts the configured widths back (an RR import's preflight). */
int svc_check_mode_receive_profile_widths(const dsd_opts* opts, const dsd_state* state, dsdneoUserDecodeMode mode,
                                          int nfm_hz, int am_hz);

/**
 * @brief Note the configured digital decode modes with a running RTL front end.
 *
 * Once a live switch has moved the front end onto the digital family, the options its stream opened with no longer name
 * the modes it runs, and the modes noted here pick the FSK channel profile its CQPSK toggle returns to
 * (rtl_stream_set_digital_decode_modes()). svc_publish_symbol_profile() notes them with every profile it publishes; a
 * handler that changes the digital modes without publishing one (a config apply whose [mode] stays digital) calls this.
 * Nothing is noted for the analog family, off an RTL front end, or from a running scan row's options, which carry the
 * row's constraint rather than the configured modes.
 */
void svc_note_digital_decode_modes(const dsd_opts* opts, const dsd_state* state);

/**
 * @brief Check a channel width of analog @p kind (dsd_analog_demod) against the receive front end it would run on,
 * before anything changes.
 *
 * @p width_hz is the full RF channel-filter width in Hz, or 0 for the kind's default (runtime/analog_channel.h). A
 * width outside the kind's range (NFM 8000..25000 Hz, AM 5000..20000 Hz) is refused, and so, on a radio input while
 * DSD_NEO_CHANNEL_LPF=0 turns the channel filter off (dsd_analog_channel_lpf_off_check()), is an explicit width or the
 * AM default, at any rate. On PCM input no channel filter runs, so the width is only stored there (a switch to a radio
 * input holds it), whatever device string a live switch from an RTL-SDR left behind. On a radio input an explicit
 * width, and the AM default (AM always runs its channel filter, issue #524), is also held to the DSP rate it would run
 * at: with a running RTL-family stream, the front end's own check at its published demod
 * rate (rtl_stream_check_analog_profile(), which also logs a refusal with the validator's text); without one, the rate
 * an RTL-SDR or rtl_tcp input's DSP bandwidth (rtl_dsp_bw_khz) gives. Other inputs are checked by their next stream
 * start, against the rate the device delivers. The unset NFM default is never refused. Callers decide whether the width
 * is in use; this only says whether the front end would take it. A rate refusal's reason names the width, the rate,
 * the widest width that rate filters and the fix (svc_describe_analog_refusal()). The validator's full text is logged
 * (by the front end, with a stream running).
 *
 * @param why      Receives a short reason on refusal, for a toast (may be NULL).
 * @param why_size Size of @p why.
 * @return 0 when the width may be applied, -1 otherwise.
 */
int svc_check_analog_bandwidth(const dsd_opts* opts, const dsd_state* state, int kind, int width_hz, char* why,
                               size_t why_size);

/**
 * @brief Check a channel width of analog @p kind against an RTL-SDR or rtl_tcp input reopened at DSP bandwidth
 * @p rtl_bw_khz.
 *
 * For a change that reopens the device at another DSP bandwidth (a config apply whose [input] sets rtl_bw_khz, handed
 * over as the bandwidth it runs at), where the running stream's rate says nothing about the rate the width will run
 * at. The range is checked as svc_check_analog_bandwidth() checks it; an explicit width, or the AM default, must then
 * fit the rate @p rtl_bw_khz gives, and a refusal is reported and logged the same way. A value above every selectable
 * DSP bandwidth that no width fits is refused as the setting it is, with the DSP bandwidths that would fit, rather
 * than as a rate. The unset NFM default (0) and @p rtl_bw_khz <= 0 are never refused for a rate.
 *
 * @return 0 when the width may be applied, -1 otherwise (reason in @p why, may be NULL).
 */
int svc_check_analog_bandwidth_for_rtl_bw(int kind, int width_hz, int rtl_bw_khz, char* why, size_t why_size);

/**
 * @brief Check a channel width of analog @p kind against the rules that hold at every rate.
 *
 * The range, and DSD_NEO_CHANNEL_LPF=0 against an explicit width or the AM default; the checks that hold a width to a
 * rate (svc_check_analog_bandwidth_for_rtl_bw(), svc_check_analog_bandwidth_at_rate()) ask these first. The unset NFM
 * default (0) is never refused.
 *
 * @return 0 when the width may be applied, -1 otherwise (reason in @p why, may be NULL).
 */
int svc_check_analog_bandwidth_any_rate(int kind, int width_hz, char* why, size_t why_size);

/**
 * @brief Check a channel width of analog @p kind against DSP rate @p rate_hz a change is about to run (issue #701): the
 * rate a running I/Q replay re-plans to (svc_replay_planned_rate_hz()), where the running stream's rate says nothing
 * about the rate the width will run at.
 *
 * The rules every rate shares (svc_check_analog_bandwidth_any_rate()), then an explicit width, or the AM default,
 * must fit @p rate_hz; a refusal is reported and logged as svc_check_analog_bandwidth() reports one, with the DSP
 * bandwidth as the fix. The unset NFM default (0) and @p rate_hz <= 0 are never refused for a rate.
 *
 * @return 0 when the width may be applied, -1 otherwise (reason in @p why, may be NULL).
 */
int svc_check_analog_bandwidth_at_rate(int kind, int width_hz, int rate_hz, char* why, size_t why_size);

/**
 * @brief A short reason the front end refused a channel width of analog @p kind (@p width_hz: 0 for the kind's
 * default), for a toast.
 *
 * Where the input's DSP rate cannot filter the width, it names the width, the rate, the widest width it filters and the
 * fix: the DSP bandwidths that fit, which every input's rate follows (a live radio runs at its DSP bandwidth, a
 * SoapySDR or Airspy device stepped to it; a bandwidth change re-plans an I/Q replay, whose rate named is then the one
 * the stream publishes). A refusal that rate does not explain points at the log.
 */
void svc_describe_analog_refusal(const dsd_opts* opts, int kind, int width_hz, char* why, size_t why_size);

/**
 * @brief A short reason the front end refused a scan leave's return to the analog monitor (issue #578), and what the
 * monitor runs instead, for a toast.
 *
 * The leave asks for the configured width of analog @p kind (@p width_hz: 0 for the kind's default) at the rate the
 * scan left the front end on, which a row's retune can have moved off the DSP bandwidth: the rate named is the one the
 * stream holds requests to (rtl_stream_get_request_rate_hz(), current from the moment a retune or start settles it,
 * where the metrics rate follows only with the next I/Q block), as in "NFM 16 kHz does not fit the 16 kHz DSP rate".
 * What follows says what the decoder settled on: @p runs_hz > 0, "the monitor keeps NFM 12.5 kHz" (the width the
 * monitor kept); 0, "the monitor is back on the NFM default"; -1, "the AM default does not fit it either" (nothing was
 * changed; nothing more is said when the refused width was that default). A refusal that rate does not explain (no
 * rate published, or one the width fits) points at the log. Fits a toast with its "Refused: " prefix.
 */
void svc_describe_monitor_return_refusal(const dsd_opts* opts, int kind, int width_hz, int runs_hz, char* why,
                                         size_t why_size);

/**
 * @brief Set the configured channel width of analog @p kind (DSD_APP_CMD_NFM_BANDWIDTH_SET for NFM,
 * DSD_APP_CMD_AM_BANDWIDTH_SET for AM), live when that kind's monitor runs.
 *
 * Refuses, and changes nothing, a width outside 0 or the kind's range, and, while the width is in use -- the configured
 * analog preset runs that kind (the scan scope's configured view, so a typed digital scan row on an analog session
 * still holds it), or the scan has an analog row or target of that kind without a width of its own, on air or waiting
 * to be visited (dsd_engine_scan_runs_configured_nfm_width(), _am_width()) -- one the front end would refuse
 * (svc_check_analog_bandwidth()). The command edits the configured width rather than suspending a row's scope, so it
 * never disturbs the acquisition a row has made (svc_store_analog_width_setting()), and a row's leave keeps the edit:
 * a row's own width of that kind (an nfm row's --nfm-bandwidth-hz, an am row's --am-bandwidth-hz, issue #526) stays in
 * force until the row leaves, and the edit reaches the front end with the next row that takes the configured width or
 * the leave. A width in force is handed to
 * a running RTL front end (svc_publish_analog_bandwidth()): on the analog monitor a width-only change redesigns the
 * channel filter at the next block, over the history the filters hold, so no sample is lost while the filter stays
 * on (an NFM edit to or from the unset default can turn it off or on where it is off by default). A request the front
 * end refuses there after all (a retune moved the rate since the check) is refused here too, with the previous width
 * put back; one refused where it lands is put back by the command drain, before its next command
 * (svc_take_monitor_request_outcome()). Anywhere else (another
 * preset, a typed digital scan row on an analog session, CQPSK toggled on under -fA, a stopped stream) the stored width
 * applies the next time that kind's analog profile is requested or the stream opens.
 *
 * On audio input with a rigctl peer that demodulates it (issue #621) no channel filter runs, so no rate check applies:
 * the width is the passband the peer is asked for while the monitor of that kind runs, and the edit is asked of the
 * peer at once, whether or not it changed the request in force, while that request reads the width
 * (svc_rigctl_follow_edit(), with @p guarded as it takes it). A peer that refuses it, or whose reply is lost, gets the
 * previous width back, asked again the same way, best-effort, since it may run either: a retry of the width in force
 * goes back to the very same request. The edit is then refused ("AM bandwidth -> 8 kHz: the rigctl peer refused the
 * passband"). Decoder thread only.
 *
 * @return 0 when stored, -1 when refused (reason in @p why).
 */
int svc_set_analog_bandwidth(dsd_opts* opts, const dsd_state* state, int kind, int width_hz, int guarded, char* why,
                             size_t why_size);

/**
 * @brief Put the width of analog @p kind back after the front end refused the width in force, keeping @p kept_hz.
 *
 * On the analog monitor outside a scan the configured width is the one the front end runs, so it takes @p kept_hz.
 * Under a scan row (issue #526) the front end can run a row's own NFM width instead, the one on air or one a retune
 * still in flight has not moved it off, which never becomes the configured width: that goes back to
 * @p configured_before_hz, what it was before the refused change (-1: the refused request changed none, and it stays),
 * which a row without a width of its own runs as well; while the row on air sets its own width, the width in force
 * takes @p kept_hz. Decoder thread only.
 */
void svc_restore_analog_width(dsd_opts* opts, const dsd_state* state, int kind, int kept_hz, int configured_before_hz);

/**
 * @brief Count a setting the decoder put back because the receiver (the front end or a rigctl peer) refused it: a mode or
 * width restored at once or where its request landed, a row edit undone (issue #1024). Every restore site calls it; a
 * check that refuses before anything changed does not. svc_setting_put_back_count() reads the count, which app-control
 * compares across a command and a drain (a config file loaded this session then turns autosave off). Decoder thread only.
 */
void svc_note_setting_put_back(void);
unsigned int svc_setting_put_back_count(void);

/**
 * @brief Store @p width_hz (0 for the default) as the configured width of analog @p kind, and nothing else.
 *
 * The one writer of the two width settings, for callers that have already decided the width: svc_set_analog_bandwidth()
 * and putting back a width the front end refused. It edits the configured width of either kind without suspending a
 * scan row's scope (dsd_scan_mode_set_configured_analog_width(), issue #526), so a row's leave keeps the edit; an nfm
 * or am row's own width stays in force over an edit of its kind until the row leaves.
 * dsd_scan_mode_configured_analog_width() reads the configured widths, dsd_app_analog_width_setting_hz() the ones in
 * force. Decoder thread only.
 *
 * @return 1 when the width is now in force in dsd_opts, 0 when a row's own width shadows it or without @p opts.
 */
int svc_store_analog_width_setting(dsd_opts* opts, const dsd_state* state, int kind, int width_hz);

/**
 * @brief Hand the configured width of analog @p kind to a running RTL front end, as a live analog profile request.
 *
 * Does nothing unless the options in force run an analog preset of @p kind with a stream running. A switch onto the
 * analog family or onto the kind, a CQPSK toggle back to it or a scan row's leave that the demod thread has not taken
 * yet has its queued width replaced; a request that replaces a leave's this way carries the leave on, so a refusal
 * where it lands is reconciled as the leave's would be (svc_leave_channel_scan()). Under a scan row's suspended scope
 * (dsd_scan_mode_updating()) it waits: the scoped command dispatcher calls it again once the row's constraint is back,
 * so a typed digital row keeps its own profile. CQPSK toggled on under an analog preset keeps the front end off the
 * monitor, whether the demod thread has taken that toggle yet or not (rtl_stream_requested_cqpsk(), which answers for
 * every request queued); svc_toggle_rtl_cqpsk() turning it off requests the analog profile with the configured width.
 * For callers that changed the width (the width commands, a config apply), with @p configured_before_hz the configured
 * width of @p kind from before their change, which the record keeps for a refusal where the request lands
 * (svc_restore_analog_width()). Decoder thread only: it keeps the record svc_take_monitor_request_outcome() reads.
 *
 * @return 0 when requested or when there is nothing to request; -1 when the front end refused the request (at the rate
 *         it publishes now, logged with the validator's text), which leaves its receive profile as it was.
 */
int svc_publish_analog_bandwidth(const dsd_opts* opts, const dsd_state* state, int kind, int configured_before_hz);

/**
 * @brief svc_publish_analog_bandwidth() for a "this channel" width edit applied on air (issue #518): asks a running RTL
 * front end for the width now in force, the scan row's own, under the same conditions, and marks the request as the
 * row edit's (svc_monitor_refusal::row_edit), so a refusal where it lands puts that edit back
 * (dsd_app_scan_row_edit_settle_refusal()) and never touches the configured width, which the edit did not change.
 *
 * @return 1 when a request was queued; 0 when there is nothing to request (no RTL front end running the analog
 * family of @p kind, a scan row's scope updating, or CQPSK asked for), so no refusal can follow; -1 when the front end
 * refused it at once.
 */
int svc_publish_row_analog_width(const dsd_opts* opts, const dsd_state* state, int kind);

/**
 * @brief Whether the last monitor request queued is a "this channel" width edit's (svc_publish_row_analog_width())
 * that has not reached the front end: still queued, refused, or replaced before the demod thread took it, on the
 * stream running now. A width edit made then is one more the front end has run none of, so the width from before the
 * first of them stays the one a refusal can have left it on. Read it before queuing the next request. 0 without radio
 * support.
 */
int svc_row_width_request_not_run(void);

/**
 * @brief Note a change of the configured width of analog @p kind from @p configured_before_hz, made after the requests
 * of the command that made it, without asking the front end for anything.
 *
 * For a config apply, whose [analog] can change a width it asks the front end for nothing about (the kind not in force,
 * the kind a switch in the same config leaves, or one a scan row's own width shadows) or whose request does not carry
 * the width from before it (a switch onto the kind): while the last request made has not reached the front end (the
 * apply's own, the scope's resume included, or an earlier one), @p configured_before_hz is that kind's width from
 * before the first change the front end ran none of, unless an earlier change of that kind set one, as
 * svc_publish_analog_bandwidth() notes a width command's change of a kind not in force. A refusal where a later request
 * of that kind lands then puts that width back under a scan row (svc_restore_analog_width()). Does nothing without a
 * running RTL front end. Decoder thread only.
 */
void svc_note_analog_width_change(const dsd_opts* opts, const dsd_state* state, int kind, int configured_before_hz);

/**
 * @brief Leave the conventional channel scan (dsd_engine_channel_scan_leave()) from a command, and keep what became of
 * its return to the analog monitor for the command drain (issue #578).
 *
 * Every interactive leave calls this rather than the engine: a scanner stop, a tuner release, trunking taking the
 * tuner, a manual tune off a typed list, a channel-map adopt or clear, a RadioReference import and the leave after a
 * command that stopped the scanner. Under an analog preset with an RTL stream running, a leave that asked the front end
 * back onto the configured analog profile is recorded like the analog monitor requests this module makes
 * (svc_take_monitor_request_outcome()), whether the request was queued (and may yet be refused where it lands) or
 * refused at once, which queues nothing. The front end keeps its receive profile either way, and a typed digital row's
 * channel profile never touched the width setting, so the drain reconciles the decoder with what it kept. A leave that
 * asked the monitor for nothing (a digital session, no scan active) leaves the record of the last request alone.
 * Decoder thread only.
 *
 * @return As dsd_engine_channel_scan_leave(): 1 queued, -1 refused at once, 0 nothing asked of the monitor.
 *
 * A stop ends a paused -Y scan too (issue #671): it clears dsd_state::lcn_scan_paused and a resume still pending, and
 * leaves dsd_state::operator_tuned alone, since the tuner stays with the operator. A paused list was already left, so
 * the manual session it stops goes on: no call ends and the monitor is asked for nothing.
 */
int svc_leave_channel_scan(dsd_opts* opts, dsd_state* state);

/**
 * @brief Pause the running -Y scan (dsd_engine_channel_scan_pause(), issue #671) from a command, and keep what became
 * of its return to the configured monitor for the command drain, as svc_leave_channel_scan() keeps a leave's (issue
 * #578).
 *
 * @p in_place 1 when no tune follows (a tuner release), so the carrier's decoding is forgotten; 0 after an accepted
 * tune, whose carrier boundary already forgot it. The scan keeps its list, cursor, avoids and session edits, and waits
 * for svc_resume_channel_scan(). Decoder thread only; safe under the P25 SM tick guard its caller holds.
 *
 * @return As dsd_engine_channel_scan_leave(): 1 queued, -1 refused at once, 0 nothing asked of the monitor.
 */
int svc_pause_channel_scan(dsd_opts* opts, dsd_state* state, int in_place);

/**
 * @brief Resume the paused -Y scan (dsd_engine_channel_scan_resume(), issue #671) from a command.
 *
 * A resume that finds no row (NO_ROW) or whose row is refused (REFUSED) leaves the scan paused, with the reason on the
 * status line; the undo of a refused typed row's attempt goes through svc_pause_channel_scan(), installed as the
 * engine's pause hook, which records its return to the monitor (issue #578), whether the refusal comes now or late. A
 * resume still pending answers PENDING and does nothing more. Decoder thread only; safe under the P25 SM tick guard the
 * guarded scanner commands hold.
 *
 * @return A DSD_SCAN_RESUME_* result.
 */
int svc_resume_channel_scan(dsd_opts* opts, dsd_state* state);

/**
 * @brief dsd_engine_trunk_scan_pause_ex_locked() with its return to the configured monitor (@p out->monitor_request,
 * @p out not NULL) recorded for the command drain as svc_leave_channel_scan() records a -Y stop's (issue #578).
 *
 * Only the record: the caller holds the P25 SM tick guard and settles @p out->restart_gain (svc_pause_trunk_scan_*).
 */
int svc_trunk_scan_pause_and_record(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_pause_kind kind,
                                    dsd_trunk_scan_leave_report* out);
/** @brief dsd_engine_trunk_scan_resume_ex_locked(), a refused retune's return to the monitor recorded as a pause's. */
int svc_trunk_scan_resume_and_record(dsd_opts* opts, dsd_state* state, dsd_trunk_scan_leave_report* out);

/**
 * @brief dsd_engine_trunk_scan_goto_locked() with what a resume-at that stayed paused asked of the receiver recorded
 * for the command drain (issue #644): its return to the configured monitor (@p out->monitor_request), as
 * svc_trunk_scan_resume_and_record() records a refused resume's (issue #578). The caller holds the P25 SM tick guard
 * and settles @p out->restart_gain (svc_scan_goto_entry()). @p out must not be NULL.
 */
dsd_scan_goto_result svc_trunk_scan_goto_and_record(dsd_opts* opts, dsd_state* state, int index,
                                                    dsd_trunk_scan_goto_report* out);

/**
 * @brief Send the scan in force to the row a frequency typed by hand picked (@p match, from
 * dsd_engine_scan_entry_match()) and hold it there, marked an entry hold (issue #644 D1).
 *
 * Takes the P25 SM tick guard (the frequency entry is not a guarded command) around the go-to: a running -Y scan's
 * dsd_engine_channel_scan_goto_row(), a paused one's (or one with a resume pending)
 * dsd_engine_channel_scan_resume_at(), a trunk scan's dsd_engine_trunk_scan_goto_locked(), running or paused. A
 * trunk-scan resume-at that stays paused has its return to the configured monitor recorded (issue #578) and reopens
 * the stream on the configured gain when the target ran its own, as a refused resume does; a -Y resume-at's undo
 * records its own through the pause hook. The scan's own tune moves the receiver, both legs where the scan uses both,
 * and its landing applies the row's settings. The outcome goes on the status line (svc_scan_entry_toast_outcome()); a
 * failure the scan kept from within the call is dropped, since that toast names it. Decoder thread only.
 *
 * @return The go-to's dsd_scan_goto_result; DSD_SCAN_GOTO_REFUSED for NULL arguments or no row matched.
 */
int svc_scan_goto_entry(dsd_opts* opts, dsd_state* state, const dsd_scan_entry_match_t* match);

/**
 * @brief `y` or DSD_APP_CMD_SCAN_RESUME over an entry (issue #644 D1): a running scan's entry hold is released, so the
 * scan continues from the row (dsd_engine_channel_scan_entry_release(), dsd_engine_trunk_scan_entry_release_locked()),
 * and an entry still waiting on its tune is left to land, with that said. The caller holds the P25 SM tick guard (both
 * are guarded commands). Decoder thread only.
 *
 * @return 1 when it handled the command (released, or still waiting), with the toast set; 0 when no running scan has
 * an entry hold or an entry waiting, and the command keeps its own meaning (a trunk scan pauses, -Y stops).
 */
int svc_scan_entry_continue(dsd_opts* opts, dsd_state* state);

/* "#65535 " and a 63-byte label or id, terminated. */
#define DSD_TRUNK_SCAN_TOAST_NAME_SIZE 80

/** @brief A --trunk-scan target as every toast names it (issue #672, #644): "#<ordinal> <label>", the list position and
 * label column the avoided channel list shows, or the id when the target has no label. The id alone names nothing on
 * Android, whose target ids are entry UIDs. An ordinal of 0 (none known) leaves the position out. Returns @p out. */
const char* svc_trunk_scan_toast_name(uint32_t ordinal, const char* label, const char* id, char* out, size_t out_size);

/** @brief Put what a go-to of @p match came to (@p result, @p park_hz from its report, 0 for -Y) on the status line
 * (issue #644): Holding, waiting for the tune, or the failure, with the row's name. A HOLDING with @p engine_toasted
 * (the call itself put a text there) leaves that text. A PENDING outcome is remembered in the state's own slot
 * (DSD_STATE_EXT_APP_SCAN_ENTRY) for svc_scan_entry_settle(). */
void svc_scan_entry_toast_outcome(dsd_state* state, const dsd_scan_entry_match_t* match, dsd_scan_goto_result result,
                                  long park_hz, int engine_toasted);
/** @brief Once per command drain (issue #644): name an entry's late failure the scan kept, once, by the name the scan
 * recorded (dsd_engine_scan_entry_take_failure()), so an entry no toast began is named too; or the hold of an entry
 * that was waiting and has landed. */
void svc_scan_entry_settle(dsd_state* state);
/** @brief `Scan continues`: `y` released an entry hold (issue #644). */
void svc_scan_entry_toast_continues(dsd_state* state);
/** @brief The entry waiting still waits on its tune (issue #644): `y` says so, naming its row. */
void svc_scan_entry_toast_waiting(dsd_state* state);
/** @brief Append to the toast in dsd_state::ui_msg why an entry on a row's frequency stayed a plain tune (@p match with
 * no row chosen and an AVOIDED, LIST_OFF or WIDTH reason, issue #644 D5): the row named as the entry toasts name it
 * (a trunk-scan target while @p opts runs one) when that fits, else as "that row" or "that target". */
void svc_scan_entry_toast_reason(const dsd_opts* opts, dsd_state* state, const dsd_scan_entry_match_t* match);

/** @brief Tune receiver frequency (Hz), RTL or a rigctl peer, on every build; caller owns trunking and call bookkeeping. */
/* A tune the user asked for. An accepted one is a carrier boundary (dsd_engine_carrier_boundary(), issue #575); the
   _locked form is for a caller that holds the P25 SM tick guard. */
int svc_rtl_set_freq(dsd_opts* opts, dsd_state* state, uint32_t hz);
int svc_rtl_set_freq_locked(dsd_opts* opts, dsd_state* state, uint32_t hz);
/* The tune alone, the io/control leg of svc_rtl_set_freq() with its pending manual-tune record (issue #671), for a
   caller that runs the carrier boundary itself: once something else (a scan's pause) has run after the tune, or as the
   operator's (DSD_CARRIER_BOUNDARY_OPERATOR_TUNE, issue #903). */
int svc_rtl_tune_only(dsd_opts* opts, dsd_state* state, uint32_t hz);
/* The carrier boundary of a tune the operator made (dsd_engine_carrier_boundary(), DSD_CARRIER_BOUNDARY_TUNE): the
   receiver may now be on another network, so the DMR Tier III channels the air taught go with it
   (dmr_t3_chan_network_changed(), discussion #900 F2). Every app-control tune boundary runs this; a -Y step, a replay
   retune and a signal search visit run the boundary alone. @p guard_held as the boundary's. */
void svc_operator_carrier_boundary(dsd_opts* opts, dsd_state* state, int guard_held);
/* svc_operator_carrier_boundary() of a tune that is the operator's whatever operator_tuned says
   (DSD_CARRIER_BOUNDARY_OPERATOR_TUNE, issue #903): the frequency entry's and a spectrum tap's. */
void svc_operator_tune_carrier_boundary(dsd_opts* opts, dsd_state* state, int guard_held);
/* io_control_set_freq_tagged(), every app-control tune's io/control leg: a rigctl peer's confirmed move to another
   frequency is noted to the engine (dsd_engine_note_rigctl_retune(), issue #834), as the backend's own legs note it. */
int svc_io_control_tune(dsd_opts* opts, dsd_state* state, uint32_t hz, uint64_t* out_pending_id);
/** The tune leg of a frequency entry (svc_rtl_tune_only()'s shape): an RTL_STREAM_TUNE_* result or a refusal. */
typedef int (*svc_tune_leg_fn)(dsd_opts* opts, dsd_state* state, uint32_t hz);

/**
 * @brief Tune to a frequency the operator entered over a running trunk scan, and pause the scan once the tune is
 * accepted (issue #671).
 *
 * Takes the P25 SM tick guard (the frequency entry is not a guarded command) for the whole step: the tune through
 * @p tune_leg (NULL: svc_rtl_tune_only()); then, when it was applied or is pending, the pause
 * (dsd_engine_trunk_scan_pause_ex_locked(), DSD_TRUNK_SCAN_PAUSE_TUNE) with its return to the configured monitor
 * recorded for the command drain as a -Y stop's is (issue #578), the TUNE carrier boundary, and, when the target left
 * ran a tuner gain of its own, a stream restart on the configured gain. A tune that is refused or deferred leaves the
 * scan running, untouched. Decoder thread only; radio builds (the frequency entry is a radio build's command).
 *
 * @param out_paused May be NULL. Set to 1 when the scan paused, else 0 (no coordinator behind the flag included).
 * @return The tune leg's result.
 */
int svc_pause_trunk_scan_for_tune(dsd_opts* opts, dsd_state* state, uint32_t hz, svc_tune_leg_fn tune_leg,
                                  int* out_paused);

/**
 * @brief Pause the running trunk scan where it is, no tune following (`y`, a tuner release; issue #671).
 *
 * dsd_engine_trunk_scan_pause_ex_locked() with DSD_TRUNK_SCAN_PAUSE_IN_PLACE, its return to the configured monitor
 * recorded as a -Y stop's is (issue #578), and a stream restart on the configured gain when the target left ran its
 * own. The caller holds the P25 SM tick guard. Decoder thread only.
 *
 * @return 0 when the scan is paused (or already was), -1 when no trunk scan runs.
 */
int svc_pause_trunk_scan_in_place(dsd_opts* opts, dsd_state* state);

/**
 * @brief Resume the paused trunk scan on the target it left (dsd_engine_trunk_scan_resume_ex_locked(), issue #671).
 *
 * A resume whose retune is refused leaves the scan paused; its return to the configured monitor is recorded as a
 * pause's is, and the stream reopens on the configured gain when the target runs its own, as at a pause. The caller
 * holds the P25 SM tick guard. Decoder thread only.
 *
 * @return As dsd_engine_trunk_scan_resume_ex_locked(): 0 running, 1 running with the park in flight, -1 no trunk scan,
 * -2 preparation failed, -3 retune refused (both failures leave the scan paused, with the reason on the status line).
 */
int svc_resume_trunk_scan(dsd_opts* opts, dsd_state* state);

/**
 * @brief How many radio streams app-control has started (svc_rtl_restart_locked()), from 0; always 0 without radio
 * support.
 *
 * A scoped command compares it across its run to tell whether it started a stream while a scan row's scope was
 * suspended (issue #578): that stream opened on other settings than the row the resume puts back (a reopen on the
 * configured settings, a rollback's restart on the row as the stream it replaced ran it). The record of the last analog
 * monitor request goes with the stream it counts (svc_take_monitor_request_outcome()). Decoder thread only, as every
 * restart is.
 */
unsigned int svc_rtl_start_count(void);

/**
 * @brief Whether a tune is unfinished, so that the options may name a channel the receiver is not on: a correlated one
 * in flight or failed and not rolled back yet (dsd_trunk_tuning_pending_request()), any retune the receiver holds and
 * has not answered (rtl_stream_tune_outstanding()), or a manual one that did not land and whose failure is not taken
 * yet (dsd_engine_manual_tune_unlanded()). Decoder thread only.
 */
int svc_tune_in_progress(void);

#ifdef USE_RADIO
/**
 * @brief Note what the running radio stream runs, before a command changes anything, for every start the command makes
 * until svc_rtl_release_running_stream() (issue #1072).
 *
 * The frequency is where the receiver was last tuned: a tune DSD-neo did not make (--rtl-udp-control) moves only the
 * receiver, and a start whose options still name the old frequency opens there. Not beside rigctl, on a stream DSD-neo
 * cannot tune, during a tune, or while a scan runs. And whether a trunked P25 Phase 2 call is followed there: its 6000 sym/s CQPSK profile is a grant's, which no
 * option names, so a start on the same receiver, frequency and decode mode, the command's own or the one that puts the
 * input back, opens on it, and the decoder goes on with the call. Any other start opens on its options' default, as does
 * one under a scan row, during a tune, or while a receive request waits. Decoder thread only.
 */
void svc_rtl_hold_running_stream(const dsd_opts* opts, const dsd_state* state);

/** @brief End svc_rtl_hold_running_stream(). */
void svc_rtl_release_running_stream(void);

/**
 * @brief Name in @p opts the frequency the held receiver is tuned to (svc_rtl_hold_running_stream()), for a config that
 * reopens it: its rollback starts from there, and a frequency the config names is kept as named. One the options did not
 * name is another carrier: its boundary runs here. Nothing with no stream held. Caller holds the P25 SM tick guard.
 */
void svc_rtl_adopt_receiver_frequency(dsd_opts* opts, dsd_state* state);
#endif

/** @brief What became of the last analog monitor request (svc_take_monitor_request_outcome()). */
typedef enum {
    SVC_MONITOR_REQUEST_NONE = 0,   /**< None outstanding, still pending, or its stream is gone. */
    SVC_MONITOR_REQUEST_TAKEN,      /**< Taken by the demod thread, or made of a stream app-control has replaced since
                                         (svc_rtl_start_count()). */
    SVC_MONITOR_REQUEST_REFUSED,    /**< Refused where it landed (a retune moved the demod rate after it was checked),
                                         or a scan leave's return to the monitor refused at once. */
    SVC_MONITOR_REQUEST_SUPERSEDED, /**< Never taken: a later request replaced it in the stream's queue, or a retune's
                                         receive family retired it (RTL_STREAM_RX_REQUEST_REPLACED). */
} svc_monitor_request_outcome;

/** @brief A refused analog monitor request and what the front end kept (svc_take_monitor_request_outcome()). */
typedef struct {
    int kind;          /**< dsd_analog_demod the request asked for. */
    int width_hz;      /**< The configured width of that kind it carried (0 = default). */
    int kept_analog;   /**< 1: the front end stayed on the analog family; 0: on the digital family it was asked to
                            leave, so a switch onto the analog monitor did not happen. */
    int kept_kind;     /**< The dsd_analog_demod the analog family kept, on its monitor output or off it (a typed
                            digital row's profile): another kind than @c kind when a switch between FM and AM did not
                            happen. */
    int kept_width_hz; /**< The configured analog width the analog family kept (0 = the kind's default, AM's
                            included). */
    int configured_before_hz; /**< The configured width of @c kind the front end ran before the refused change: from
                                   before the change the request carried, or, when it replaced earlier changes the front
                                   end ran none of and kept another width, from before the first of them of that kind
                                   (a width change of that kind made while the other kind ran counts, and one of the
                                   other kind never does); -1: none. */
    int kept_monitor; /**< 1: the analog family kept its monitor output, which runs @c kept_width_hz; 0: the digital
                           family, or the analog family under a symbol profile applied on its own (a typed digital scan
                           row's channel profile, CQPSK), where @c kept_width_hz is a setting, not a width that runs. */
    int scan_leave;   /**< 1: a scan leave's return to the monitor (svc_leave_channel_scan()), a request that replaced
                           one before it reached the front end, or the default a refused leave fell back on, or the
                           mode a refused leave put back asked for (svc_publish_symbol_profile_after_scan_leave()). */
    int superseded;   /**< 1: a receive request was queued after this one, from anywhere (a CQPSK toggle, a symbol
                           profile), and decides what the front end runs; one that replaced this request before it
                           reached the front end carries its record on instead, so it never counts. */
    int row_edit;     /**< 1: a "this channel" width edit's request (svc_publish_row_analog_width()). */
} svc_monitor_refusal;

/**
 * @brief Collect what became of the last analog monitor request queued from app-control: a width change
 * (svc_publish_analog_bandwidth()), the analog profile svc_publish_symbol_profile() requests for a switch onto the
 * monitor, between FM and AM, or a republish, a CQPSK toggle back to the monitor (svc_toggle_rtl_cqpsk()), or a scan
 * leave's return to the monitor (svc_leave_channel_scan()).
 *
 * Reports each request once. SVC_MONITOR_REQUEST_REFUSED fills @p out (may be NULL) with what the request carried and
 * what the front end kept, as the stream recorded it when it refused (rtl_stream_receive_request_refusal()): the caller
 * puts the configured width back to the one the monitor kept, or the decoder back on the mode it had before a switch
 * onto the monitor, or between FM and AM, the front end did not make, or reconciles a refused scan leave. A leave
 * refused at once queued nothing, so once the requests queued before it have settled, what the front end publishes says
 * what it kept (rtl_stream_get_analog_profile(), rtl_stream_get_analog_setting()): the monitor's kind and the width
 * its channel filter runs (one the DSP rate limits reads as the kind's default), or off the monitor the digital family
 * or the kind and width setting the analog family runs, which a refusal where the request landed records too, so both
 * timings read the same kind kept (never the one the leave asked for). It reads TAKEN when the front end publishes the
 * monitor the leave asked for (a retune in flight, or a request queued before the leave, left it on a rate and a
 * monitor that run it), a leave for the kind's default included when the monitor's channel filter runs that default's
 * design (the AM default, published as 6 kHz). A request
 * made of a stream app-control has replaced since (a restart, a reopen, an input switch, a rollback's restart:
 * svc_rtl_start_count() moved) reads TAKEN, whatever the old stream did with it: the new stream opened on the options
 * it was given, not on the old one's requests, and what it publishes says nothing of the old one's refusal. A refusal,
 * at once or where the request landed, of a request that a receive request queued after it, from anywhere, has
 * superseded (a CQPSK toggle, a symbol profile) is reported with svc_monitor_refusal::superseded set: that later
 * request decides what the front end runs, so a refused scan leave is left to it, a switch onto the monitor armed
 * before the leave included, while any other refused switch onto the monitor the front end did not make still goes
 * back. A request the demod thread never took reads SUPERSEDED (issue #578): a later request that did not take the
 * record over (a switch to the digital family, an engine's analog request) replaced it in the stream's queue, or a
 * retune's receive family retired it (a scan that goes on to an analog row), so the front end neither ran nor refused
 * it, and what replaced it decides what the front end runs. There is nothing to reconcile then, and a switch onto the
 * monitor armed before the request stays armed for the next monitor request to settle. Decoder thread only.
 *
 * @return svc_monitor_request_outcome.
 */
int svc_take_monitor_request_outcome(const dsd_opts* opts, const dsd_state* state, svc_monitor_refusal* out);

/**
 * @brief Whether applying Airspy settings to a running Airspy reopens it (svc_airspy_apply_config()), rather than
 * applying them live: a new sample rate or serial, or a DSP bandwidth other than the stream opened with. A reopen runs
 * at the rate the device delivers for the new settings. The monitor volume is read from the options as each block
 * plays, so a new one alone reopens nothing (issue #1072); a config apply decides what one beside other changes does.
 */
int svc_airspy_settings_reopen(const dsd_airspy_config* previous, const dsd_airspy_config* next, int previous_bw_khz,
                               int next_bw_khz);

/**
 * @brief The DSP menu's CQPSK toggle on a running RTL front end (DSD_APP_DSP_OP_TOGGLE_CQ).
 *
 * Flips the CQPSK state the front end was last asked for (rtl_stream_requested_cqpsk(): the state the requests the
 * demod thread has not taken yet leave it on, whoever queued them, otherwise the state it publishes) and queues it for
 * the demod thread, leaving the symbol profile and timing alone. Turning CQPSK off under an analog preset returns to
 * the analog monitor through the analog profile alone, with the configured kind and channel width, which turns CQPSK
 * off as it enters the monitor: no CQPSK-off profile is queued that the demod thread could take on its own. When the
 * front end refuses that profile (its rate cannot filter the width, the AM default included), CQPSK stays on, whether
 * the refusal comes at once or where the request lands, rather than leaving the monitor output on the FSK profile.
 * Decoder thread only.
 */
void svc_toggle_rtl_cqpsk(const dsd_opts* opts);

// Per-protocol inversion toggles
/** @brief Toggle X2-TDMA symbol inversion. */
void svc_toggle_inv_x2(dsd_opts* opts);
/** @brief Toggle DMR symbol inversion. */
void svc_toggle_inv_dmr(dsd_opts* opts);
/** @brief Toggle dPMR symbol inversion. */
void svc_toggle_inv_dpmr(dsd_opts* opts);
/** @brief Toggle M17 symbol inversion. */
void svc_toggle_inv_m17(dsd_opts* opts);

#ifdef USE_RADIO
// RTL-SDR configuration and lifecycle helpers
/**
 * @brief Switch the active input to the RTL-family device the options name and restart the stream, without acquiring;
 * caller holds the P25 SM tick guard.
 *
 * The caller holds the guard from before it rewrites the device string until it has settled the start (issue #578):
 * the watchdog reads the input, and may retune it, under that guard, so the rewrite, the start and, when the start
 * fails, putting back the input that ran and starting it again all happen inside one hold.
 *
 * @return 0 when the stream started; nonzero otherwise, as svc_rtl_restart_locked().
 */
int svc_rtl_enable_input_locked(dsd_opts* opts, dsd_state* state);
/**
 * @brief Check the configured analog width against the RTL-SDR input DSD_APP_CMD_RTL_ENABLE_INPUT would open.
 *
 * Asked before the switch rewrites the input and tears down the running stream. The configured analog preset's
 * explicit width, or the AM default (as RTL_SET_BW holds them, a typed digital scan row included), must fit the rate the
 * RTL DSP bandwidth (rtl_dsp_bw_khz) gives the device the switch opens (svc_rtl_row_destination()): an RTL-SDR from an
 * Airspy spec or "rtl", rtl_tcp from an rtl_tcp spec. The switch is refused while a scan is in force
 * (ui_input_switch_refused(), issue #671), so no scan row's width meets it. A SoapySDR or I/Q replay input is reopened at a rate its device or capture sets, which its start holds only
 * the width it opens on to, the one in force (under a digital scan row, none). The unset NFM default is never
 * refused. An explicit width, or the AM default, is refused, whatever the rate, while DSD_NEO_CHANNEL_LPF=0 turns the
 * channel filter off. A rate refusal's reason names the width, the rate, the widest width it filters and the DSP
 * bandwidths that would fit; the validator's text is logged.
 *
 * @return 0 when the switch may go ahead, -1 otherwise (reason in @p why, may be NULL).
 */
int svc_check_rtl_input_analog_width(const dsd_opts* opts, const dsd_state* state, char* why, size_t why_size);
/**
 * @brief The device DSD_APP_CMD_RTL_ENABLE_INPUT opens (issue #634), the first of: the running radio spec unless it is
 * an Airspy one; the radio spec a switch to PCM replaced (dsd_opts::radio_in_dev) unless it is an Airspy one; "rtl".
 */
void svc_rtl_row_destination(const dsd_opts* opts, char* out, size_t out_size);
/**
 * @brief Check the configured analog width against the Airspy DSD_APP_CMD_AIRSPY_ENABLE_INPUT would open (issue #578).
 *
 * Asked before the switch rewrites the input and tears down the running one. The Airspy runs at the DSP bandwidth,
 * which the live rate step lands its capture rate on (issue #806), so the width is held to that bandwidth as an
 * RTL-SDR's is, after the rule every rate shares (an explicit width, or the AM default, is refused while
 * DSD_NEO_CHANNEL_LPF=0 turns the channel filter off). The width held is the one svc_check_rtl_input_analog_width()
 * holds, the configured analog preset's (the switch is refused while a scan is in force, issue #671). The unset NFM
 * default is never refused.
 *
 * @return 0 when the switch may go ahead, -1 otherwise (reason in @p why, may be NULL).
 */
int svc_check_airspy_input_analog_width(const dsd_opts* opts, const dsd_state* state, char* why, size_t why_size);
/**
 * @brief A short reason the last stream start failed, for a toast (issue #578).
 *
 * Call it right after a failed start (svc_rtl_restart(), svc_rtl_enable_input_locked()), while @p opts still
 * describes the input that failed. When the start refused its analog width (rtl_stream_start_analog_refusal()), the
 * reason is the one a check before the change gives: DSD_NEO_CHANNEL_LPF=0 turning off the filter the width needs, or
 * the width, the DSP rate the device delivered, the widest width that rate filters and the DSP bandwidths that would
 * fit; a width the rate fits, refused for another reason, points at the log.
 * Otherwise it names the input that did not start (svc_radio_input_label()) and points at the log. The start already
 * logged its own text, so this logs nothing.
 *
 * @return 1 when the start refused its analog width, 0 when it failed for another reason.
 */
int svc_describe_start_failure(const dsd_opts* opts, char* why, size_t why_size);
/**
 * @brief The kind of radio input @p opts describes, as the stream classifies its device string, for a toast's "the %s
 * input" (issue #1027): "Airspy", "SoapySDR", "rtl_tcp", "I/Q replay", "I/Q stream", "IF audio", else "RTL-SDR"
 * (NULL options included). A static string.
 */
const char* svc_radio_input_label(const dsd_opts* opts);
/**
 * @brief Whether the stream that just started, on the input @p opts describes, takes the analog monitor of @p kind at
 * @p width_hz (0 = the kind's default) at the rate it delivers (issue #578).
 *
 * For a start that opened on other settings than the ones the stream is about to be asked for: a config apply's reopen
 * runs inside a scan row's suspended scope, so its start held the configured settings to the delivered rate, not the
 * row's analog monitor, which the resume asks for next. Asks the stream (rtl_stream_check_analog_profile(), which logs
 * a refusal) at the rate it published when it started. A refusal's reason, for a toast, is worded as
 * svc_describe_start_failure() words a start's own: the width against that rate with the fix for what sets it, or the
 * environment rule.
 *
 * @return 0 when the stream takes it; -1 when it refuses it (reason in @p why, may be NULL).
 */
int svc_check_started_stream_analog(const dsd_opts* opts, int kind, int width_hz, char* why, size_t why_size);

/** @brief Restart the RTL stream if active, tearing down any existing context. */
int svc_rtl_restart(dsd_opts* opts, dsd_state* state);
/** Restart without acquiring; caller holds the P25 SM tick guard. */
int svc_rtl_restart_locked(dsd_opts* opts, dsd_state* state);

/**
 * @brief The DSP rate a running I/Q replay, or raw I/Q stream (issue #743), will run at for a DSP bandwidth request of
 *        @p bw_khz from @p bw_source with the TETRA decoder on or off (@p frame_tetra), when that request re-plans it
 *        (issue #701). Decoder thread.
 *
 * For a check made before a change puts the request in force (a config's preflight, RTL_SET_BW's and a mode change's
 * width checks): a width the change leaves in force is held to this rate, not the running stream's.
 *
 * @return The rate in Hz when the input in force is a replay with a stream running and the request plans a chain other
 *         than the one it runs (rtl_stream_replay_replan_check_request()), or a stream whose spec plans a rate other
 *         than the one it runs (dsd_input_dsp_stream_plan_check()); 0 otherwise: no replay or stream runs, it keeps
 *         its chain (the running stream's rate holds), or no chain reaches the request (the re-plan refuses it, with
 *         the planner's reason).
 */
int svc_replay_planned_rate_hz(const dsd_opts* opts, const dsd_state* state, int bw_khz, int bw_source, int frame_tetra,
                               int analog_family);

/**
 * @brief Whether a running receiver's IF audio input refuses a request for DSP bandwidth @p bw_khz with the TETRA
 *        decoder on or off (@p frame_tetra), because its source rate plans another DSP rate for it than the one it
 *        runs (issue #947): the input keeps the rate its start planned, and changes it only at a restart. Decoder
 *        thread.
 *
 * @return 1 when refused, @p why (may be NULL) then saying why; 0 otherwise, and for any other input.
 */
int svc_if_audio_replan_refused(const dsd_opts* opts, const dsd_state* state, int bw_khz, int frame_tetra, char* why,
                                size_t why_size);

/**
 * @brief Whether a receiver's IF audio input @p spec, opened with no stream running, refuses the analog monitor of
 *        @p kind at the raw configured width @p width_hz (0: the kind's default, whichever filter the rate turns on for
 *        it, DSD_NEO_CHANNEL_LPF included) at the DSP rate it is planned to for DSP bandwidth @p dsp_bw_khz with the
 *        TETRA decoder on or off after the change (@p tetra_after), against the band the options' IF carries at the
 *        sound card's 48 kHz (issue #1027): the check the stream's start makes (rtl_stream_analog_fits_band()), asked
 *        before anything is stored. Decoder thread.
 *
 * @return 1 when refused, @p why (may be NULL) then saying why; 0 when it fits, or @p spec plans no rate (its own
 *         refusal says why).
 */
int svc_if_audio_planned_band_refusal(const dsd_opts* opts, const char* spec, int kind, int width_hz, int dsp_bw_khz,
                                      int tetra_after, char* why, size_t why_size);

/** What svc_rtl_replay_replan_locked() did (issue #701). */
typedef enum {
    SVC_REPLAY_REPLAN_FAILED = -1,  /**< the profile is back, and no stream runs: the caller's start-failure path */
    SVC_REPLAY_REPLAN_KEPT = 0,     /**< no replay runs, or it already runs the chain the options plan */
    SVC_REPLAY_REPLAN_REOPENED = 1, /**< the replay reopened at the new chain where it stopped */
    SVC_REPLAY_REPLAN_REFUSED = 2,  /**< the profile is back, and the replay runs its chain; @c why says why */
} svc_replay_replan_result;

/** Put back the receive profile a re-plan's caller found: frame flags, modulation, symbol profile, and the requested
    DSP bandwidth with its source (dsd_opts_set_rtl_dsp_bw()). */
typedef void (*svc_replay_profile_restore_fn)(dsd_opts* opts, dsd_state* state, const void* ctx);

/**
 * @brief Re-plan a running I/Q replay's rate chain for the decode mode and DSP bandwidth the options now hold, and
 *        reopen it where it stopped (issue #701). Caller holds the P25 SM tick guard; decoder thread.
 *
 * Does nothing unless the input in force is a replay (dsd_opts_input_is_iq_replay()) with a stream running, and
 * nothing when the options plan the chain it runs. A plan no chain reaches is refused before anything stops: @p restore
 * puts the caller's profile back and @p why gets the planner's reason. Otherwise the stream stops with the decode clock
 * kept on the capture (the media time goes on from the checkpoint, so it never runs backwards), the reader's checkpoint
 * is taken (rtl_stream_replay_checkpoint()), and a start resumes from it. A start that fails puts the profile back and
 * starts the previous chain from the same checkpoint, and the refusal is reported; when that start fails too, the
 * stream is stopped as any other stop stops it (svc_rtl_stop_locked()) and the caller's start-failure path runs.
 *
 * @param reason          What changed, for the log ("the TETRA decoder", "a 24 kHz DSP bandwidth").
 * @param out_dsp_rate_hz [out] The DSP rate the new chain runs at; may be NULL.
 * @param out_resampled   [out] 1 when the new chain resamples the capture; may be NULL.
 * @return An svc_replay_replan_result.
 */
int svc_rtl_replay_replan_locked(dsd_opts* opts, dsd_state* state, const char* reason,
                                 svc_replay_profile_restore_fn restore, const void* restore_ctx,
                                 uint32_t* out_dsp_rate_hz, int* out_resampled, char* why, size_t why_size);

/**
 * @brief Re-plan a running fixed live stream (a raw I/Q stream) for the decode mode and DSP bandwidth the options now
 *        hold, through a restart that reconnects (issues #743 D7, #947). Caller holds the P25 SM tick guard; decoder
 *        thread.
 *
 * The stream twin of svc_rtl_replay_replan_locked(). Does nothing unless the input in force is a fixed live stream
 * (dsd_opts_input_is_fixed_stream()) with a stream running, and nothing when its source rate plans the rate it runs.
 * The plan is asked from the spec before anything stops (dsd_input_dsp_stream_plan_check()): one no chain reaches is
 * refused, @p restore puts the caller's profile back and @p why gets the planner's reason, the stream running on.
 * Otherwise the stream restarts (svc_rtl_restart_locked(): it reconnects, or binds again, and the decoder takes a
 * stream gap). A start that fails puts the profile back and starts the previous chain again, and the refusal is
 * reported; when that start fails too, no stream runs and the caller's start-failure path runs.
 *
 * @param reason          What changed, for the log.
 * @param out_dsp_rate_hz [out] The DSP rate the plan lands on; may be NULL.
 * @return An svc_replay_replan_result.
 */
int svc_fixed_stream_replan_locked(dsd_opts* opts, dsd_state* state, const char* reason,
                                   svc_replay_profile_restore_fn restore, const void* restore_ctx,
                                   uint32_t* out_dsp_rate_hz, char* why, size_t why_size);
/**
 * @brief Start the input the options describe again after the start on the input that replaced it failed, or ran but
 * was undone, without acquiring; caller holds the P25 SM tick guard (issue #578).
 *
 * Every rollback restart goes through it: Input > Switch source, a DSP bandwidth change (RTL_SET_BW) and a config
 * apply putting back the input that ran, and an Airspy settings reopen putting back the settings it replaced
 * (svc_airspy_apply_config()). The change already
 * stopped the stream that ran, which closed its I/Q capture (--iq-capture) with what it had recorded, and a start opens
 * the capture file anew, writing over it. So a recovery start of a radio input never reopens the capture, which stays
 * off for the rest of the session (iq_capture_requested cleared), and the log says so, naming the file: kept, when the
 * start the change made failed before it opened the capture file (its analog check, a device that did not open, a
 * capture writer that failed before its open), or written over by that start, when it had opened it
 * (rtl_stream_start_opened_capture(): the capture writer's sidecar or thread, its workers or the device's
 * streaming failed after that, or it ran and the change was undone). An input that is not RTL-family (PCM, which no
 * change closes) needs no start: it is running again once the options describe it. A radio stream that ran behind it
 * (a switch to PCM leaves the stream running, recording) is not started again, but the change stopped it all the same
 * (@p stream_stopped), so the capture stops for the session the same way, and the log says so: the next radio start
 * would write over what that stream recorded.
 *
 * The input starts on the receive profile the stream the change stopped ran. That is the options in force, except
 * under a scan row's suspended scope (a config apply), where the options hold the configured settings while the stream
 * ran the row's constraint over them (dsd_scan_mode_suspended_effective()): a typed digital row's profile, or an
 * analog row's own width, at a rate that need not run the configured analog width (a DSP bandwidth lowered while a
 * digital row ran leaves it one the rate cannot filter, which a start on the configured monitor would refuse, leaving
 * no input). The start opens on the row's constraint, and the configured settings go back once it has, for the
 * scope's resume to put the row back over.
 *
 * The failed start can also have latched a failure of the input that replaced the one that ran for the session (an
 * Airspy that did not open latches a device failure, which turns the session's normal end into a failure exit:
 * dsd_engine_run_with_lifecycle()), and a PCM input's start takes back none. So the failure the session had latched
 * before the change (@p failure_before, with its provenance and write count) is put back once the stream the change
 * left is stopped, before the restart starts anything: a failure the restarted stream latches stands, including one
 * its threads latch before its start returns (an Airspy's monitor thread when the device stops at once), and a device
 * or stream open that succeeds takes back an open failure put back (dsd_input_failure_open_succeeded(): the input that
 * ran opened again, so its earlier open failure is stale). The put-back replaces only the change's own write, read
 * before the stop (issue #1027): it is refused once anything else wrote the latch, and never replaces a failure that
 * is not an open's (a receiver that ended, a replay that could not be read), which holds for the session. A restart
 * that fails keeps the failure it latched, even the very one put back (an Airspy that again does not open), or, having
 * latched none (it wrote nothing to the latch, or left it clear: an Airspy that opened, then failed), the change's,
 * with no input running, checked and written in one locked step (dsd_input_failure_restore_if_unchanged()). What the
 * restart wrote is told by the latch's write count (dsd_input_failure_generation()), not its value.
 *
 * @param stream_stopped 1 when a radio stream ran before the change (state->rtl_ctx), which the change stopped: the
 *                       input's own, or one running behind a PCM input.
 * @param capture_before 1 when the I/Q capture was on before the change (dsd_opts::iq_capture_requested): a restart of
 *                       a stream that ran turns it off before its start (svc_rtl_restart_locked(), issue #743 B16),
 *                       so one the change found on and that is off now stopped during the change.
 * @param failure_before The input failure latched before the change started anything, read whole
 *                       (dsd_input_failure_get_record()); NULL leaves the latch alone.
 * @param out_capture_stopped Set to 1 when the capture was turned off here or during the change, else 0 (may be NULL).
 * @return 0 when the input runs again; nonzero otherwise, as svc_rtl_restart_locked().
 */
int svc_rtl_restart_recovery_locked(dsd_opts* opts, dsd_state* state, int stream_stopped, int capture_before,
                                    const dsd_input_failure_record* failure_before, int* out_capture_stopped);
/**
 * @brief Select the Airspy with @p config and reopen it, without acquiring; caller holds the P25 SM tick guard.
 *
 * Writes @p config and its device string ("airspy", or "airspy:serial=..."), then restarts the stream
 * (svc_rtl_restart_locked()) and refreshes the device info. Unlike svc_airspy_apply_config_locked(), a start that
 * fails is left as it is, with no stream: the caller, which knows what the session ran before, rolls back. Invalid
 * settings are refused before anything changes.
 *
 * @return 0 on success, -1 when the settings are invalid or the stream did not start.
 */
int svc_airspy_reopen_locked(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config);
/**
 * @brief Apply native Airspy settings to the running Airspy with the shared tuning it runs (svc_airspy_apply_config()),
 * for DSD_APP_CMD_AIRSPY_SET.
 *
 * @param out_capture_stopped Set to 1 when a reopen whose start failed put the settings it replaced back and started
 *                            them again without the I/Q capture, which stays off for the session
 *                            (svc_rtl_restart_recovery_locked()), else 0 (may be NULL).
 * @return As svc_airspy_apply_config().
 */
int svc_airspy_apply(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config, int* out_capture_stopped);

typedef struct {
    uint32_t frequency;
    int bandwidth;
    double squelch;
    int volume;
    /* The squelch's mode and AUTO margin beside its level (dsd_opts::rtl_squelch_mode, rtl_squelch_margin_db); zeros
       are a level squelch. */
    int squelch_mode;
    int squelch_margin_db;
    /* Where the bandwidth came from (dsd_opts::rtl_dsp_bw_source), put back with it. */
    int bandwidth_source;
    /* With @c has_squelch_standing, the squelch fields and the analog default's standing (issue #899), put back whole in
       place of the three squelch fields above, so a failed apply leaves the default where it stood. */
    int has_squelch_standing;
    dsd_squelch_standing squelch_standing;
} svc_airspy_tuning;

/** Apply native settings and shared tuning together; restore prior tuning on failure.
 * opts holds the requested tuning and the previous native settings on entry. A reopen, and the restart of the previous
 * settings after one that fails, run inside one hold of the P25 SM tick guard, which the watchdog reads the input
 * under. */
int svc_airspy_apply_config(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                            const svc_airspy_tuning* previous_tuning);
/** Apply and roll back without acquiring; caller holds the P25 SM tick guard. */
int svc_airspy_apply_config_locked(dsd_opts* opts, dsd_state* state, const dsd_airspy_config* config,
                                   const svc_airspy_tuning* previous_tuning);
/**
 * @brief Select the RTL-SDR the input opens: by @p serial when it is non-NULL and non-empty (exact, as
 *        dsd_rtl_serial_is_valid() allows), else by @p index (a negative one reads as 0).
 *
 * The spec alone names the dongle: the device field of the spec the next open reads is rewritten with it
 * (dsd_app_rtl_device_spec_field(), dsd_rtl_spec_set_device()): the running spec when the RTL-SDR runs, else the one
 * the RTL-SDR row opens, keeping its tuning, created when none is remembered. Everything is checked and the new spec
 * built before anything changes. With the RTL-SDR running, the stream restarts on the new dongle (the open selects it
 * from the spec); a start that fails puts the spec that ran back and starts that dongle again
 * (svc_rtl_restart_recovery_locked(), without the I/Q capture, which a stream that ran recorded), all inside one hold
 * of the P25 SM tick guard, as the Airspy reopen does. Otherwise the spec waits for the next start.
 *
 * @param out_capture_stopped Set to 1 when the restart of the dongle that ran turned the I/Q capture off, else 0 (may
 *                            be NULL).
 * @return 0 when the new dongle runs (or waits for the next start); DSD_ERR_NOT_SUPPORTED, with nothing changed, on an
 *         input that has no local RTL-SDR to select (an rtl_tcp server, SoapySDR, an Airspy, an input with fixed
 *         tuning, a next open that is another radio); -1 on a refused serial or a spec the field does not fit,
 *         nothing changed; else the failed start's code, the previous dongle put back.
 */
int svc_rtl_set_device(dsd_opts* opts, dsd_state* state, int index, const char* serial, int* out_capture_stopped);
/** @brief Set RTL manual gain (0–49), clamping and restarting if needed. DSD_ERR_NOT_SUPPORTED, with nothing changed and
 * no restart, on an input with fixed tuning (dsd_opts_input_has_fixed_tuning()). */
int svc_rtl_set_gain(dsd_opts* opts, dsd_state* state, int value);
/**
 * @brief Set RTL DSP baseband bandwidth (kHz, dsd_analog_rtl_dsp_bw_is_selectable()), restarting if needed.
 *
 * An unsupported value becomes the 48 kHz default (dsd_analog_rtl_dsp_bw_or_default()). Every live radio runs every
 * selectable bandwidth, an Airspy included (its capture rate is stepped to it, issue #806). A bandwidth an analog
 * channel width in use cannot run at, on a live radio, whose DSP rate this sets, is refused and nothing changes: the
 * width is never clamped to fit. The widths held to it are the configured analog preset's explicit width, or the AM
 * default, which AM always filters at (a typed digital scan row on an analog session included), beside it the
 * configured width of a kind while the scan has an analog row or target of that kind without a width of its own to
 * visit (issue #526, dsd_engine_scan_runs_configured_nfm_width(), _am_width()), and, since the reopened stream starts
 * on the settings in force, the width in force while an analog scan row runs the analog family: the row's own width, or
 * the configured width of its kind the row runs. @p why receives a short reason naming both values, the widest width
 * the bandwidth filters and the fix on that refusal (may be NULL): narrow the width first, or, for a scan row's own
 * width, which the width controls do not edit, keep a wider DSP bandwidth ("DSP BW 12 kHz cannot filter the scan row's
 * NFM 12.5 kHz (max 9.6 kHz); keep a wider DSP bandwidth"). The validator's full text is logged. The reopen is also
 * refused while DSD_NEO_CHANNEL_LPF=0 turns off the channel filter that width needs, which its start would refuse at
 * any rate.
 *
 * A bandwidth it takes reopens the running RTL-family input under one hold of the P25 SM tick guard. A reopen whose
 * start fails is left with no stream and @p why empty, for the caller that knows the input that ran to put it back
 * (DSD_APP_CMD_RTL_SET_BW does, issue #578): a SoapySDR or Airspy device delivers a rate the bandwidth sets, which no
 * check before the reopen knows, and any device can fail to open.
 *
 * @return 0 when stored (and reopened); -1 with @p why set when refused before anything changed; otherwise the failed
 *         restart's nonzero result, with @p why empty.
 */
int svc_rtl_set_bandwidth(dsd_opts* opts, dsd_state* state, int khz, char* why, size_t why_size);
/** svc_rtl_set_bandwidth() without acquiring; caller holds the P25 SM tick guard. */
int svc_rtl_set_bandwidth_locked(dsd_opts* opts, dsd_state* state, int khz, char* why, size_t why_size);
/** @brief Set RTL monitor/non-symbol gain multiplier (clamped to 0–3). */
int svc_rtl_set_volume_mult(dsd_opts* opts, int mult);
/** @brief Toggle RTL bias tee (applied live when stream active). DSD_ERR_NOT_SUPPORTED, with nothing changed, on an input
 * with fixed tuning (dsd_opts_input_has_fixed_tuning()). */
int svc_rtl_set_bias_tee(dsd_opts* opts, const dsd_state* state, int on);
/**
 * @brief Why a radio control failed when the receiver itself was the cause, as the reason a "Failed:" toast gives
 * (issue #518 D6): "the RTL-SDR is being reset; try again in a moment" while a USB RTL-SDR is reset and reopened,
 * "the rtl_tcp server is not connected" while an rtl_tcp input has no connection.
 *
 * Decoder thread. @p device_rc is the control's own result: RTL_DEVICE_EBUSY or RTL_DEVICE_ENOTCONN names the cause;
 * any other value (a result that does not carry it, or 0 before trying) asks the running stream
 * (rtl_stream_control_unavailable()).
 *
 * @return The reason, or NULL when the receiver is not the cause.
 */
const char* svc_radio_control_unavailable_text(int device_rc);
/** @brief Set rtl_tcp adaptive buffering in the options and on a running rtl_tcp stream. DSD_ERR_NOT_SUPPORTED, with nothing changed,
 * on an input with fixed tuning (dsd_opts_input_has_fixed_tuning()). */
int svc_rtltcp_set_autotune(dsd_opts* opts, const dsd_state* state, int on);
/** @brief Set carrier/error-based auto PPM in the options and on a running stream. DSD_ERR_NOT_SUPPORTED, with nothing changed,
 * on an input with fixed tuning (dsd_opts_input_has_fixed_tuning()). */
int svc_rtl_set_auto_ppm(dsd_opts* opts, const dsd_state* state, int on);
/** @brief Hand the running stream the front-end settings a config can name (auto_ppm, iq_balance, iq_dc_block) as @p opts
 * hold them (issue #1072). One it runs already changes nothing; no stream takes them at its open. Decoder thread. */
void svc_rtl_hand_over_front_end(const dsd_opts* opts, const dsd_state* state);
#endif

/**
 * @brief Set the squelch threshold from a decibel value.
 *
 * Built with or without radio support: on audio input it sets the level the PCM monitor compares (issue #628).
 * Negative values are a threshold in dB. Zero or above switches the squelch off,
 * the same meaning 0 carries in the `sql` field of an input string and in the
 * `rtl_sql` config key; a 0 dB threshold is full scale and would never open.
 * The value is the configured default: while a scan row or target overrides the
 * squelch, the row's threshold stays in force (dsd_scan_mode_set_configured_squelch()).
 * @p state may be NULL when no scan scope can exist. Although @p state is const, the
 * call writes the scan scope attached to it: call it only on the decoder thread with
 * the live state, never with a frontend snapshot (dsd_app_get_latest_snapshot()).
 */
int svc_rtl_set_sql_db(dsd_opts* opts, const dsd_state* state, double dB);

/**
 * svc_rtl_set_sql_setting()'s refusals, apart from DSD_ERR_NOT_SUPPORTED (-2): a NOISE setting on the AM monitor of
 * audio input (dsd_squelch_noise_has_no_fm(); on a radio input it runs as AUTO, issue #899 D4), and an AUTO setting on
 * audio input, where it has no channel power to learn a floor from (issue #628).
 */
enum { SVC_SQL_NOISE_NEEDS_FM = -3, SVC_SQL_AUTO_NEEDS_RADIO = -4 };

/**
 * @brief Set the configured squelch to a whole setting (issue #518 follow-up): a level, the auto squelch with its
 * margin, or the noise squelch with its quieting. As svc_rtl_set_sql_db(), a scan row's own squelch stays in force
 * until the scanner leaves it. Returns 0, -1 for NULL arguments, a margin outside 3..30 or a level that is not a
 * number, SVC_SQL_NOISE_NEEDS_FM for NOISE on the AM monitor of audio input, or SVC_SQL_AUTO_NEEDS_RADIO for AUTO on
 * audio input.
 */
int svc_rtl_set_sql_setting(dsd_opts* opts, const dsd_state* state, const dsd_squelch_setting* setting);

/**
 * @brief Hand a running radio receiver the squelch gate of the channel the decoder committed (issue #899): the analog
 * default put where it belongs first (dsd_squelch_analog_default_sync()), then the engine's settle
 * (dsd_engine_receiver_gate_settle()), which resolves it afresh (under a scan scope a command suspended, the row's,
 * from what the command left) and writes it tagged with that channel once the receiver is on it; while the drain
 * applies a command, after the command. A gate the receiver already runs is not written again; nothing off a radio
 * input. Decoder thread.
 */
void svc_rtl_push_channel_squelch(dsd_opts* opts, const dsd_state* state);

#ifdef __cplusplus
}
#endif

#endif /* DSD_NEO_INCLUDE_DSD_NEO_APP_CONTROL_SERVICES_H_ */
