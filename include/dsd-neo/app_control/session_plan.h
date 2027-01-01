// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The start of a saved system or of a scan: whether it can start, the arguments the decoder gets, and what the
 * typed options may hold: the decode flag, a system's own extra options and the app's.
 *
 * Nothing here opens, writes or reads a file or the environment. Options are read as the decoder reads its command line,
 * so another option's value is never taken for an option ("-c -7" does not name a folder), and nothing after a "--" that
 * is no value counts.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_PLAN_H
#define DSD_NEO_APP_CONTROL_SESSION_PLAN_H

#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <string>
#include <vector>

namespace dsd_session {

/* ---- What a start takes from the app ---- */

/** The app receiver: one that replaces the receiver of every radio start while it is set. */
struct AppReceiver {
    /** "usb", "airspy" or "rtltcp"; empty while each system runs on its own. */
    Text kind;
    Text rtl_serial;
    Text host;
    int port = 1234;
    AirspyInput airspy;
    /** The stored choice cannot be used: a radio start is refused rather than run on any receiver. */
    bool damaged = false;
};

constexpr const char16_t* kDefaultSquelch = u"noise+10";
constexpr int kDefaultMaxGapMs = 200;
constexpr int kDefaultPrerollMs = 200;

/** The app's own settings, which fill what a system leaves open, and what one start adds to them. */
struct StartPrefs {
    /** They could not be read, and what follows is nobody's choice: every start is refused. */
    bool settings_unread = false;
    int gain_db = 30;
    int ppm = 0;
    int bandwidth_khz = 48;
    bool bias_tee = false;
    bool skip_encrypted = true;
    bool persist_lockouts = true;
    bool auto_ppm = false;
    bool relaxed_crc = false;
    double hangtime_sec = 2.0;
    Text extra_args;
    /** What squelch_default_valid() takes. Anything else runs as kDefaultSquelch. */
    Text squelch_default = kDefaultSquelch;
    bool record_calls = false;
    bool record_unknown_only = false;
    int analog_max_gap_ms = kDefaultMaxGapMs;
    int analog_preroll_ms = kDefaultPrerollMs;
    /** The folder the call recordings go to; empty for a start that names none. */
    Text recording_folder;
    /** There is no storage for call recordings. */
    bool recording_unavailable = false;
    /** The file this start records I/Q to, and how large it gets; empty for a start that records none. */
    Text iq_capture_path;
    int iq_capture_max_mb = 0;
    AppReceiver app_receiver;
    /** Whether the built arguments are checked as the decoder checks them. A row about to be saved is not: that is the
        start's to do, with the app's extra options as they are then. */
    bool check_structure = true;
    /** The host is a desktop window, whose own options no field may name (window_extra_error()). */
    bool desktop_window = false;
    /** An entry of the shared library is started, whose fields may not name those options in any program. */
    bool library_start = false;
    /** The program writes the options of the front end and of the sound output itself, before these arguments. Else they
        say that the decoder has no front end, and PulseAudio's name for the output. */
    bool host_options_apart = false;
    /** DSD_NEO_CONFIG as the decoder will read it, for a typed --profile; empty for none. */
    std::string config_path;
};

/* ---- A whole start ---- */

/** Why a start is refused. */
struct Refusal {
    SessionArgsError error = SessionArgsError::None;
    /** A closer sentence than the refusal's own (error_message()); None when there is none. */
    Message message;
};

/** @brief The sentence @p refusal shows: the closer one if it has one, else the refusal's own. */
Message refusal_message(const Refusal& refusal);

/** What build_start() gives: the arguments without the program's name, or why there are none. */
struct StartArgs {
    std::vector<Text> args;
    Refusal refusal;
    /** For ExtraStructure alone. */
    ArgvFault fault;
};

/** @brief The arguments @p system starts with. They hold its keys: never show or store them, and erase_args() them after use.
 * The library erases those it drops and the copy its parser reads, not every shorter-lived text: the keys stay in
 * @p system for as long as its owner keeps it. */
StartArgs build_start(const SystemInput& system, const StartPrefs& prefs);

/** @brief Why @p system cannot start, as far as its receiver, its input and what they can decode tell: what is asked
 * before a receiver is touched. build_start() refuses each of these too. */
Refusal preflight(const SystemInput& system, const StartPrefs& prefs);

/** @brief Why @p system would not start as it is saved, on its own receiver and whatever the app receiver is; None when
 * it would. */
Message saved_row_error(SystemInput system, StartPrefs prefs);

/** @brief Who mends the refusal @p error of a start of @p system: "receiver" for the app receiver, "appExtras" for the
 * app's extra options, else "item", the system itself; "" for None. @p system is the one the refused start ran on: with
 * an app receiver, as apply_app_receiver() left it, or a fault of that receiver is taken for the system's. */
const char* refusal_owner(SessionArgsError error, const SystemInput& system, const StartPrefs& prefs);

/** @brief Overwrites the text of @p args, which can hold keys, and empties the list. */
void erase_args(std::vector<Text>* args);

/** @brief Whether the decoder takes @p args, built arguments that were changed since. @p config_path: as in StartPrefs. */
bool argv_sound(const std::vector<Text>& args, const std::string& config_path);

/** @brief AirspyRange for the first enabled range of @p ranges that an Airspy cannot tune, named in it; else None. */
Message airspy_ranges_error(const std::vector<SearchRange>& ranges);

/** One DMR Tier III channel: its logical number and its frequency, 0 for one that is hidden. */
struct DmrChannel {
    int lpcn = 0;
    std::int64_t hz = 0;
};

/** @brief The file a start passes with --dmr-chan-overrides (SystemInput::dmr_overrides_path); empty for no channels. */
std::string dmr_channels_csv(const std::vector<DmrChannel>& channels);

/* ---- A scan over lists of targets ---- */

/** What the engine runs a list's dwell and hold of 0 at. */
constexpr int kDefaultScanDwellMs = 3000;
constexpr int kDefaultScanHoldMs = 1200;

/** What one session scans. */
struct ScanTargets {
    /** The file of each list, in the order the engine numbers them. */
    std::vector<Text> csv_paths;
    /** The frequency the receiver is opened on. */
    Text first_freq_mhz;
    /** Whether a target of any of the lists is TETRA DMO, one of a list that starts switched off included. */
    bool tetra = false;
};

/** What build_scan() gives: the arguments without the program's name, or why there are none. */
struct ScanArgs {
    std::vector<Text> args;
    /** The sentence of the refusal; None when there is none. */
    Message refusal;
    /** Its field is None unless the decoder's own checks refuse the arguments. structure_advice() then says what to do. */
    ArgvFault fault;
};

/** @brief The arguments that scan @p targets on the receiver and with the scan options of @p list, the first of the
 * session's lists. The others have no say: scan_join_conflict() tells which can go with it. */
ScanArgs build_scan(const ScanListInput& list, const ScanTargets& targets, const StartPrefs& prefs);

/** @brief Why the app receiver or the app's extra options keep a scan on @p tuner from starting: ReceiverDamaged,
 * ReceiverOptionAppExtras, ReceiverArgsAppExtras or None. build_scan() asks it first. */
SessionArgsError scan_receiver_error(TunerInput tuner, const StartPrefs& prefs);

/** @brief Why no scan can start with the app's extra options, whatever its lists; None when one can. */
SessionArgsError scan_extras_error(const StartPrefs& prefs);

/** @brief The DSP bandwidth in kHz a scan on @p tuner runs at: its own, else 72 with a @p tetra target, else
 * @p app_khz. */
int scan_bandwidth_khz(const TunerInput& tuner, bool tetra, int app_khz);

/** @brief ScanTetraRate when a scan with a @p tetra target would not run at a rate that decodes it; else None. */
MessageId scan_rate_error(const TunerInput& tuner, bool tetra, int app_khz);

/** @brief The first setting, in the order of the Different* sentences, that a session on @p primary would run otherwise
 * than @p other asks for; None when the two can be scanned together. Give both lists on the receiver they open, after
 * apply_app_receiver(), and with absolute paths: the files are compared as they are written. */
MessageId scan_join_conflict(const ScanListInput& primary, const ScanListInput& other, bool tetra,
                             const StartPrefs& prefs);

/** @brief Whether a scan can start held on the target @p id: it is not empty, has no control character and fits where
 * the decoder keeps it. */
bool scan_hold_id_valid(const Text& id);

/** @brief @p args, a scan's, starting held on the target @p id; empty when they scan no list or the id is not valid. */
std::vector<Text> with_scan_hold(std::vector<Text> args, const Text& id);

/* ---- The receiver of a start ---- */

/** @brief Whether @p receiver replaces the receiver of a start on @p source, or, damaged, refuses it. */
bool app_receiver_applies(const Text& source, const AppReceiver& receiver);

/** @brief Puts @p receiver in the place of @p tuner's own, unless it does not apply, is damaged or was put there before.
 * It writes the source, the RTL serial, the host, the port, the Airspy settings, the PPM correction, the bias tee and
 * app_receiver, and nothing else. @return Whether it did. */
bool apply_app_receiver(TunerInput* tuner, const AppReceiver& receiver);

/** @brief The same for a scan list, which has to go through this one: it also writes bias_text, the bias tee as
 * build_scan() checks it. A list that has an app receiver already stays as it is, whatever it holds. */
bool apply_app_receiver(ScanListInput* list, const AppReceiver& receiver);

/** The receiver a start opens. What its source does not have is empty. */
struct OpenedReceiver {
    Text source;
    /** An RTL-SDR's or an Airspy's. */
    Text serial;
    Text host;
    int port = 0;
    /** Present for a file alone. */
    OptionalText file_path;
};

/** @brief The receiver @p system opens. An input that its typed options choose is not looked for. */
OpenedReceiver opened_receiver(const SystemInput& system);

/** @brief The files that an -i among the typed options of a start opens as the input, as that start reads them: the
 * decode flag, @p system's extra options and the app's are one line to it. */
std::vector<Text> typed_input_files(const SystemInput& system, const StartPrefs& prefs);

/* ---- One field of options ---- */

/** @brief Whether @p options shows no key, writes each short option alone and holds no start on one scan target. */
bool extra_safe(const Text& options);

/** @brief extra_safe(), and nothing that a scan list decides itself: its targets, input, decode mode or scan switches. */
bool scan_extra_safe(const Text& options);

/** @brief Whether @p options would change how the decoder reads what comes after them: a "--" that is no option's value,
 * or an option at the end that still waits for its value. */
bool extra_incomplete(const Text& options);

/** @brief Why @p options conflict with the app's call recording: CallRecordingOption for the folder, the journal or the
 * deletion of recordings, CallRecordingStaticWav for a -w while @p record_calls is on, CallRecordingNoStorage for a -P
 * with @p no_storage; else None. */
SessionArgsError recording_extra_error(const Text& options, bool record_calls, bool no_storage);

/** @brief WindowOption when @p options take what a desktop window decides, or print something and end; else None. */
SessionArgsError window_extra_error(const Text& options);

/** @brief IqCaptureOption when @p options say where an I/Q capture goes or how large it gets; else None. */
SessionArgsError capture_extra_error(const Text& options);

/** @brief Whether the app's @p extra_args set the longest pause in an analog call recording themselves. */
bool extra_sets_pause_hold(const Text& extra_args);

/** @brief Whether the app's @p extra_args set how much an NFM call recording starts early themselves. */
bool extra_sets_preroll(const Text& extra_args);

/** @brief The app's @p extra_args as a scan starts with them, one space between the words. */
Text scan_extras(const Text& extra_args);

/* ---- The options of a whole start, @p app_extra_args being the app's ---- */

/** @brief Which typed field of @p system chooses the receiver, so that a receiver of @p kind ("usb", "rtltcp", "airspy")
 * written into the system would not be the one opened: ReceiverChosenDecode, ReceiverChosenExtras or
 * ReceiverChosenAppExtras; None when the choice is free. An option that two fields make together is the extra options'. */
MessageId receiver_option_conflict(const SystemInput& system, const Text& kind, const Text& app_extra_args);

/** @brief Why the app receiver, whose options come after every typed one, would not be the one opened: a
 * ReceiverOption* refusal for a field that chooses an input of another sort (-r, --iq-replay, -fU, -fB, -fP), a
 * ReceiverArgs* one for a field that keeps later options from being read; else None. */
SessionArgsError app_receiver_options_error(const SystemInput& system, const Text& app_extra_args);

/** @brief Why a start of @p system, its receiver already the one it would open, cannot record I/Q: it is no radio, an
 * option is typed, or the decode flag is none of capture_decode_flags(); None when it can. */
MessageId capture_route_error(const SystemInput& system, const Text& app_extra_args);

/** @brief The decode flags a start that records I/Q takes: those the mode picker writes. */
std::vector<Text> capture_decode_flags();

/* ---- The bandwidth a decode flag needs. @p system_khz is the system's own, 0 or less for none, and @p app_khz the
   app's. ---- */

/** @brief The DSP bandwidth in kHz a system runs at (dsp_bandwidth_khz()): its own, else 72 for TETRA, else the app's. */
int effective_bandwidth_khz(const Text& decode_flag, const Text& source, int system_khz, int app_khz);

/** @brief TetraRate when @p decode_flag is TETRA's and @p source would not run at a rate that decodes it; else None. */
SessionArgsError tetra_rate_error(const Text& decode_flag, const Text& source, int system_khz, int app_khz);

/** @brief AmBandwidth when the bandwidth of @p source cannot hold the AM channel; else None. */
SessionArgsError am_bandwidth_error(const Text& source, int system_khz, int app_khz);

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_PLAN_H */
