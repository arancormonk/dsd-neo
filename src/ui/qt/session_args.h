// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Builds the CLI-shaped argv a saved system starts with.
 *
 * Reusing the CLI parser is what buys the whole option surface, but the specs it
 * consumes are ':'-delimited strings a typo can silently mistune — so their
 * assembly lives here, in host-testable C++, rather than in QML-side JavaScript.
 * The pure function takes plain values; the QObject wrapper reads the live
 * AppPrefs and is what QML calls.
 */

#ifndef DSD_NEO_SRC_UI_QT_SESSION_ARGS_H_
#define DSD_NEO_SRC_UI_QT_SESSION_ARGS_H_

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <functional>
#include <utility>

#include <dsd-neo/core/opts.h>
#include "app_receiver.h"
#include "app_squelch_default.h"
Q_MOC_INCLUDE("decoder_host.h")

namespace dsd_qt {

class AppPrefs;
class DecoderHost;
class SavedSystemsModel;
class DecryptionProfileProvider;
class RecordingSessions;
struct SessionArgsFault;

/** @brief The app-wide defaults a saved system's overrides fall back to. */
struct SessionArgPrefs {
    int gainDb = 30;
    int ppm = 0;
    int bandwidthKhz = 48;
    bool biasTee = false;
    bool skipEncrypted = true;
    bool persistTgLockouts = true;
    bool autoPpm = false;
    /* Relaxed CRC: -F for the session, unless the extra options name the CRC policy themselves. */
    bool relaxedCrc = false;
    double hangtimeSec = 2.0;
    QString extraArgs;
    /* Issue #899: the squelch the decoder runs on a radio input's analog channels while nothing sets one
       (AppPrefs::squelch()): "off", "auto+N" or "noise+N". Every session passes it as --squelch-analog-default, but
       for "off", which passes no option. */
    QString squelchDefault = QString::fromLatin1(kAppSquelchDefault);
    /* Call recording (issue #708). The folder the session records into, from the recording store: with one, the argv
       names it (-7) and its journal (--wav-journal), records per call (-P) when recordCalls is on and records only
       unknown talkgroups (--record-unknown-only) when recordUnknownOnly is; without one (no storage to record to, or
       a validation-only build) the argv names no recording at all. */
    bool recordCalls = false;
    bool recordUnknownOnly = false;
    /* Issue #756: the longest pause one analog call recording keeps going through, in ms, sent with -P
       (--analog-record-max-gap-ms); 200 or less is off, the decoder's default. */
    int analogMaxGapMs = DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS;
    /* Issue #668: how much of what was heard just before an NFM call each recording starts with, in ms, sent with -P
       (--analog-record-preroll-ms); 0 is off. */
    int analogPrerollMs = DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS;
    QString recordingFolder;
    /* The store was asked for a folder and had none (no storage available): an extra -P is refused, since it would
       record outside any folder the app manages. False for a validation-only build, which asks for none. */
    bool recordingUnavailable = false;
    /* Issue #940: the one-shot I/Q capture a Record start asks for (never a saved preference): with a path, the argv
       carries --iq-capture <path> --iq-capture-format auto --iq-capture-max-mb <iqCaptureMaxMb>, six elements beside
       the call recording and before every typed field. A path with no positive limit is refused
       (SessionArgsError::IqCaptureRequest): an app capture always has one. */
    QString iqCapturePath;
    int iqCaptureMaxMb = 0;
    /* Issue #924: the app receiver (AppPrefs::appReceiver()) every radio start runs on while one is set;
       session_args_apply_app_receiver(). */
    AppReceiver appReceiver;
    /* Issue #1044: whether the build checks the argv's structure as the decoder will (SessionArgsError::ExtraStructure).
       Off for the save checks (session_args_saved_row_error(), a scan list's Save): they judge a row as saved, and the
       structure is the start's to judge, with whatever the app's own extra options are then. */
    bool checkStructure = true;
    /* Whether the app is a desktop window (session_args_set_desktop_window()): the extra options may then not name
       what the window decides (session_args_window_extra_error()). */
    bool desktopWindow = false;
};

/** @brief The app-wide defaults @p prefs holds, as a session starts with them; the struct's defaults for nullptr. The
 *         one mapping a saved system, Explore, search and a scan list share. */
SessionArgPrefs session_args_prefs(const AppPrefs* prefs);

/** @brief Say, once and before the first start, that the app is a desktop window: session_args_prefs() then says so. */
void session_args_set_desktop_window(bool desktop);

/** @brief Why session_args_build() refused; None means the argv is usable. */
/** Shared token gate: refuse key display and grouped short options; retain
 * single short options with attached arguments as defined by the CLI. */
bool session_args_extra_safe(const QString& tokens);
bool session_args_scan_extra_safe(const QString& tokens);
QStringList session_args_scan_build(const QVariantMap& list, const QString& firstFreqMhz, const QString& csvPath,
                                    const SessionArgPrefs& prefs, QString* error);
/**
 * @brief The argv that scans several lists in one session (issue #697): @p list's receiver and session options, one
 * --trunk-scan per path of @p csvPaths in their order (1 to DSD_TRUNK_SCAN_MAX_LISTS; list N is the Nth path), then
 * the app's options. session_args_scan_build() is this with one path.
 */
QStringList session_args_scan_build_lists(const QVariantMap& list, const QString& firstFreqMhz,
                                          const QStringList& csvPaths, const SessionArgPrefs& prefs, QString* error,
                                          bool tetraTargets = false, SessionArgsFault* fault = nullptr);
/**
 * @brief The DSP bandwidth, in kHz, a scan session started from @p list runs its radio at (issue #890, D3), as the
 * radio runs it (session_args_dsp_bandwidth_khz()): the list's own bandwidth, else, when @p tetraTargets (a TETRA DMO
 * target among any the session can visit: every list it loads, a list switched off at the start included), the 72 kHz
 * TETRA decodes at, else the app's @p prefsKhz. The one answer for the editor's App default note, the join check, the
 * analog-width warning and the argv (session_args_scan_build_lists()).
 */
int session_args_scan_list_bandwidth_khz(const QVariantMap& list, bool tetraTargets, int prefsKhz);
/**
 * @brief Why a scan session started from @p list cannot decode its TETRA DMO targets (@p tetraTargets), or empty: the
 * list's own bandwidth is not one TETRA decodes at (session_args_tetra_runs_on()). Names the fix: 72 kHz or App
 * default. Empty without TETRA targets, and for App default, which runs them at 72 kHz.
 */
QString session_args_scan_list_rate_error(const QVariantMap& list, bool tetraTargets, int prefsKhz);
/**
 * @brief @p args, a scan session's argv, starting held on target @p targetId (issue #644): `--trunk-scan-hold
 * <targetId>` after the last list's `--trunk-scan`, ahead of the extra options (a "--" among them would make it an
 * operand). Empty when @p args scans no list or the decoder cannot keep the id: empty, a control character, or more
 * bytes than dsd_opts::trunk_scan_hold_id holds.
 *
 * The only way a frontend start carries the option: the extra-option gates refuse it, since extra options are saved
 * and the hold is for one start.
 */
QStringList session_args_with_scan_hold(const QStringList& args, const QString& targetId);

/**
 * @brief Whether the decoder's structural, value and profile-source checks (dsd_cli_check_argv(), then
 * dsd_cli_check_values() and dsd_cli_check_start_profile_source(), as the Android service runs them, the last reading
 * DSD_NEO_CONFIG as the session it would start sees it, issue #1043) take @p args,
 * a built argv without its program name (issue #1044). For an argv the build already checked and then changed, such as
 * the hold session_args_with_scan_hold() adds.
 */
bool session_args_argv_sound(const QStringList& args);

/**
 * @brief The app's extra options @p extraArgs as a scan session's argv carries them, one space between the words
 * (issue #1044): a lone surrogate U+FFFD, split on ASCII whitespace, nothing trimmed. What every scan-side reading of
 * them reads.
 */
QString session_args_scan_extras(const QString& extraArgs);

/**
 * @brief Whether a held start can name target @p targetId (issue #644): not empty, no control character, and fewer
 * bytes than dsd_opts::trunk_scan_hold_id holds. session_args_with_scan_hold() takes exactly these, so a frontend
 * offers a held start only for a target this accepts.
 */
bool session_args_scan_hold_id_valid(const QString& targetId);

/** @brief The engine's default trunk-scan dwell and activity hold, in ms: what a list's 0 runs at. */
constexpr int SessionArgsScanDwellDefaultMs = 3000;
constexpr int SessionArgsScanHoldDefaultMs = 1200;

/**
 * @brief Why scan list @p other cannot join a session started from @p primary, or empty when it can (issue #697).
 *
 * The session runs one receiver and one set of scan options, @p primary's, so every setting a list puts into its argv
 * has to come out the same for both once the app-wide defaults in @p prefs fill what a list leaves unset and side files
 * are resolved to absolute paths: radio source (source type and device: Airspy or RTL-SDR serial, host and port), gain, PPM
 * correction, DSP bandwidth (as the radio runs it, session_args_scan_list_bandwidth_khz(): App default is 72 kHz when
 * @p tetraTargets, a TETRA DMO target in the session), bias tee, every other Airspy setting, voice only, skip silent
 * channels (issue #834), default dwell and hold (0 runs the engine's default), fallback talkgroups and source aliases.
 * The first that differs, in that order, is named: "Different radio source", "Different gain", "Different PPM
 * correction", "Different bandwidth", "Different bias tee", "Different Airspy settings", "Different voice-only
 * setting", "Different skip-silent setting", "Different default dwell", "Different default hold", "Different fallback
 * talkgroups" or "Different source aliases".
 */
QString session_args_scan_join_conflict(const QVariantMap& primary, const QVariantMap& other,
                                        const SessionArgPrefs& prefs, bool tetraTargets = false);

enum class SessionArgsError {
    None,
    Frequency,
    Ppm,
    Hangtime,
    KeyType,
    KeyBasic,
    KeyHex,
    KeyRc4,
    KeyScrambler,
    KeyM17Scrambler,
    KeyM17Aes,
    KeyConflict,
    ForceKey,
    UnsafeOption,
    /* Issue #524: an AM system (-fM) on a source whose audio arrives already demodulated (network or file). */
    AmNeedsRadio,
    /* Issue #524: an AM system on a radio whose DSP bandwidth cannot filter the AM channel. */
    AmBandwidth,
    /* A TETRA system (-fT) on a source that is neither a radio nor a symbol capture file: its audio arrives demodulated. */
    TetraNeedsIq,
    /* Issue #580: a file system whose recording is not set (a restored backup clears every replay recording). */
    RecordingMissing,
    /* Issue #708: extra options that say where call recordings go or delete them (-7, --wav-journal,
       --rdio-api-delete-after-upload): the app owns the folder, the journal and the deletion. */
    CallRecordingOption,
    /* Extra options that take what the desktop window decides (session_args_window_extra_error()). */
    WindowOption,
    /* Issue #708: a static WAV (-w) among the extra options while Record calls is on; the two cannot run together. */
    CallRecordingStaticWav,
    /* Issue #708: a per-call -P among the extra options while no storage is available for call recordings. */
    CallRecordingNoStorage,
    /* Issue #803: a TETRA system (-fT) on a radio whose DSP bandwidth is not a TETRA rate
       (session_args_tetra_runs_on()). */
    TetraRate,
    /* Issues #743 (D4 a), #947: a fixed live stream input a saved system would start, which the app does not offer:
       extra options that pick one (-i iqtcp:... / -i iqudp:... / -i ifaudio..., in any case), whose every earlier check
       describes the saved source, so a start would be judged, and argued, as that source; or a file source whose path
       the decoder would open as one (an ifaudio:, iqtcp: or iqudp: path). The build's message names the input. */
    FixedStreamInput,
    /* Issue #899 (B17): an extra-options field with a "--" the decoder reads as the end of its options, or one that
       ends with an option still waiting for its value (session_args_extra_incomplete()). Either would turn what the
       app appends after it, a saved squelch among them, into something else. */
    ExtraIncomplete,
    /* An RTL-SDR system (sourceType "usb") whose rtlSerial no `rtl:serial=` spec can carry
       (session_args_rtl_serial_valid()): a map the editor never checked (an import, a restored backup) would otherwise
       open another dongle, or split the spec at a ':' into fields it never meant. */
    RtlSerial,
    /* Issue #924 (A-B3): a source that is none of usb, airspy, rtltcp, udp, tcp and file (a hand-edited or crafted
       store): an unknown one would open -i <filePath>, usually -i "". */
    Source,
    /* Issue #924 (A-B1): an rtl_tcp or TCP audio host or port no endpoint spec can carry (session_args_endpoint_error()):
       "192.168.1.10:1234" would shift every field after the host, an inner space resolve to nothing. */
    Endpoint,
    /* Issue #924 (A-B4): an Airspy serial that is neither empty nor 16 hexadecimal digits, which no Airspy matches. */
    AirspySerial,
    /* A saved Airspy's settings the engine's Airspy configuration refuses outright (app_receiver_airspy_error()), such as
       a sample rate above 10000000: the start would fail after a running session stopped for it. */
    AirspySettings,
    /* Issue #924: the app receiver stored in Settings fails its rules (AppReceiver::damaged): a radio start it would
       replace refuses rather than run on any receiver. */
    ReceiverDamaged,
    /* Issue #924 (R4#4): on a start the app receiver replaced, an input mode its options cannot replace by coming last
       (-r, --iq-replay, -fU, -fB, -fP), in the decode flag, the system's extra options or the app's. */
    ReceiverOptionDecode,
    ReceiverOptionExtras,
    ReceiverOptionAppExtras,
    /* Issue #924 (R4#1): on a start the app receiver replaced, a "--", an operand or an option without its value, which
       could stop the decoder reading before the receiver's options, in the decode flag, the system's extra options or
       the app's. */
    ReceiverArgsDecode,
    ReceiverArgsExtras,
    ReceiverArgsAppExtras,
    /* Issue #924 (R4#5): an Airspy asked to tune outside its 24 to 1700 MHz: the system's frequency, or an enabled
       Signal search range. */
    AirspyFrequency,
    /* A decryption profile that resolves but is made for another protocol than the system's decode mode
       (session_args_profile_compatible()). */
    ProfileProtocol,
    /* Issue #1044: the argv the start builds is one the decoder's structural check (dsd_cli_check_argv()) or its value
       check (dsd_cli_check_values(), issue #1037) refuses: an option where a value belongs, an unknown option, a word
       that is no option, a value the value check refuses (a file name starting with '-', an -o that is no output), a
       --profile with no config to read it from or a validation of another file than its config (issue #1043), or a
       decode flag that would end the options or take what the app appends after it. SessionArgsFault says which field
       and why. */
    ExtraStructure,
    /* Issue #1037 B4: an argument a decryption profile generated (its vendor options, its --key-profile-ref) that the
       decoder's check refuses: the profile's to mend, so its sentence is the profile's own (a profileError, in the
       "encryption" category), never the field-relative one an extra option gets. */
    ProfileArguments,
    /* Issue #940 (D3): a typed --iq-capture, --iq-capture-format or --iq-capture-max-mb (either form) in the decode flag,
       the system's extra options or the app's: the app owns where a capture goes and how large it gets (Record I/Q). */
    IqCaptureOption,
    /* Issue #940 (B6): a file system whose recording is a dsd-neo I/Q capture (a name ending ".iq" or ".iq.json", any
       case), which -i would read as raw audio. */
    IqCaptureFile,
    /* Issue #940: a Record start's capture request the app itself got wrong (SessionArgPrefs::iqCapturePath with no
       positive limit); never a user's to mend. */
    IqCaptureRequest
};

/* The last SessionArgsError value. A value added after it takes its place here, and session_args_error_text() then
 * needs its text: a static_assert there holds the text table to this value. */
constexpr SessionArgsError SessionArgsErrorLast = SessionArgsError::IqCaptureRequest;

/** @brief The field a refused argv's fault lies in (issue #1044): what the user typed, or the source's other settings. */
enum class SessionArgsField {
    None,
    SystemExtras, /**< the source's own Extra decoder arguments ("extraArgs") */
    AppExtras,    /**< the app's Extra decoder arguments in Settings */
    DecodeFlag,   /**< the source's decode options ("decodeFlag") */
    Item,         /**< another of the source's settings (a stored value the app passes on) */
};

/**
 * @brief Why the decoder refuses a built argv (SessionArgsError::ExtraStructure, issue #1044): the field it lies in and
 * the decoder's own value-free sentence (dsd_cli_format_argv_refusal()), its argument number counted inside that
 * field; empty when the fault has no sentence of its own there.
 */
struct SessionArgsFault {
    SessionArgsField field = SessionArgsField::None;
    QString detail;
};

/** @brief QML's name for @p field: "systemExtras", "appExtras", "decodeFlag", "item", or "" for None. */
QString session_args_field_name(SessionArgsField field);

/**
 * @brief The sentence a structural refusal @p fault of a start of @p name shows (issue #1044): which field the decoder
 * refuses and its reason, then, with @p instruction, what to do on the failure card ("Edit the source to correct
 * them."). Never an argument's text.
 */
QString session_args_structure_text(const SessionArgsFault& fault, const QString& name, bool instruction);

/**
 * @brief Whether @p serial can name an RTL-SDR in an `rtl:serial=` spec: dsd_rtl_serial_is_valid() (1 to 127 printable
 *        ASCII characters, no ':' or '"', no space at either end), and no NUL, which that C check would read as the
 *        end of the serial. The editors' check (Util.rtlSerialValid() in qml/Util.js) is the same rule.
 */
bool session_args_rtl_serial_valid(const QString& serial);

/**
 * @brief Why @p host and @p port cannot name an rtl_tcp server or a TCP audio source, or empty (issue #924, A-B1): the
 *        host, trimmed, is letters, digits, '_', '.' and '-' only ("Enter a host name or IPv4 address."), and the
 *        port a decimal whole number from 1 to 65535 ("Enter a port from 1 to 65535."; "1e3" is none). The one rule
 *        the wizard, Explore, Signal search, the scan list and the start share (app_receiver_endpoint_error()).
 */
QString session_args_endpoint_error(const QString& host, const QVariant& port);

/**
 * @brief Whether one extra-options field @p tokens would change what follows it in the argv (issue #899, B17).
 *
 * Walked as the decoder walks its argv (option_tokens()): a "--" its long-option pass reaches, which is no long
 * option's value ("--api-token --" is one, "-c --" is not: the long pass stops at it), ends the options there, and a
 * long option that takes a value (dsd_cli_long_option_arity() DSD_CLI_LONG_NEXT) or a short one written apart from its
 * value (dsd_cli_short_option_takes_value()) as the field's last option would take the first token after the field,
 * and one that takes a value unless an option follows (DSD_CLI_LONG_NEXT_NON_OPTION) is refused without one unless the
 * CLI does without it (dsd_cli_long_option_value_optional(): --config, --validate-config). Each is refused: the app appends the decode choices and the saved squelch after the extra options, and the saved
 * choice has to stay the last word.
 */
bool session_args_extra_incomplete(const QString& tokens);

/**
 * @brief The --dmr-chan-overrides file a start of @p system passes (discussion #900 F3), or empty for none: a header
 * and one `lpcn,frequency_hz` row per entry of its dmrChannels (SavedSystemsModel::validDmrChannels(), 0 = hidden),
 * by channel. Whatever the system decodes: the decoder applies the file only to a session that decodes DMR frames
 * and runs no trunk scan, and starts any other without it, with a notice.
 *
 * session_args_build() passes the file a start wrote under the system's "dmrChanOverridesPath" field last of all, after
 * the decode flag, the system's and the app's extra options and the live radio settings: the decoder keeps the last
 * --dmr-chan-overrides, so the saved channels win over one the user typed. SessionArgsBuilder::start() writes it, for a
 * saved system's start only.
 */
QByteArray session_args_dmr_channels_csv(const QVariantMap& system);

/**
 * @brief Why the extra options @p tokens conflict with the app's call recording (issue #708), or None.
 *
 * The app chooses the folder and journal (-7, --wav-journal) and deletes recordings itself (its storage limit, never
 * --rdio-api-delete-after-upload, so no file vanishes under playback or an export), in either option form ("-7dir",
 * "--wav-journal=file"); a static WAV (-w) is refused only while @p recordCalls is on, and a per-call -P while
 * @p noStorage (no folder to record into: it would record outside the app's storage). Tokens are walked as the
 * decoder walks its argv (dsd_cli_long_option_arity(), dsd_cli_short_option_takes_value()): the value of an option is
 * never read as an option ("-c -7", "--input-level-warn-db -7"), and an option is never read as a value.
 */
SessionArgsError session_args_recording_extra_error(const QString& tokens, bool recordCalls, bool noStorage = false);

/**
 * @brief Why the extra options @p tokens take what the desktop window decides, or None: WindowOption for a front end
 * (--frontend, -N), a sound output (-o), a settings file or profile, the terminal's setup (--interactive-setup), the control
 * API (--api), which the window does not serve, and an option that prints something and ends (-h, --rtl-list, --print-config and the like) instead of listening. Walked as
 * session_args_recording_extra_error() walks them.
 */
SessionArgsError session_args_window_extra_error(const QString& tokens);

/**
 * @brief Why the extra options @p tokens take over the app's I/Q capture (issue #940, D3), or None: IqCaptureOption for
 * --iq-capture, --iq-capture-format or --iq-capture-max-mb in either form, walked as
 * session_args_recording_extra_error() walks them (another option's value is no option, a "--" that is no value ends
 * them, and no longer name such as --iq-capturex counts). --iq-replay stays usable.
 */
SessionArgsError session_args_capture_extra_error(const QString& tokens);

/**
 * @brief Why a start of @p system (its receiver, the app receiver of @p prefs applied) cannot carry an I/Q capture
 * (issue #940), or empty: the effective receiver must be an RTL-SDR, rtl_tcp or Airspy, nothing typed (the system's
 * and the app's extra options both empty), and the decode flag exactly one the mode picker writes. Ordinary start
 * checks are not repeated here.
 */
QString session_args_capture_route_error(const QVariantMap& system, const SessionArgPrefs& prefs);

/** @brief The decode flags a recording start takes: exactly those the app's mode picker writes (Util.js DECODE_MODES). */
QStringList session_args_recording_decode_flags();

/**
 * @brief Whether the extra options @p tokens set the analog pause hold themselves (--analog-record-max-gap-ms, issue
 * #756), in either option form.
 *
 * The decoder takes a long option out wherever it stands, and the last one wins, so one there decides every session
 * whatever Settings holds. Tokens are walked as session_args_recording_extra_error() walks them: another option's
 * value ("--api-token --analog-record-max-gap-ms") and anything after a "--" that is no value set nothing.
 */
bool session_args_extra_sets_pause_hold(const QString& tokens);

/**
 * @brief Whether the extra options @p tokens set the NFM pre-roll themselves (--analog-record-preroll-ms, issue #668),
 * in either option form, read as session_args_extra_sets_pause_hold() reads the pause hold.
 */
bool session_args_extra_sets_preroll(const QString& tokens);

/** Every Unicode space (QChar::isSpace(): NBSP and the rest included), '-' and ':' grouping removed, then a leading
 * 0x or 0X stripped, uppercase hex. Only for hex material (session_args_key_type_hex() types and the profile model's
 * managed hex formats): decimal keys and vendor grammars keep their own rules. QString copies cannot promise erasure;
 * never expose returned key text in diagnostics. */
QString session_args_key_hex_normalize(const QString& value);
/** Whether a direct key of @p type is hex material: hex, rc4, m17Scrambler and m17Aes. */
bool session_args_key_type_hex(const QString& type);
/** Direct key material as the decoder takes it: hex types through session_args_key_hex_normalize(), the decimal
 * types (basic, scrambler) and any other trimmed. */
QString session_args_key_value_normalize(const QString& type, const QString& value);
bool session_args_key_valid(const QString& type, const QString& value);
/** The profile protocol's own rule for a direct key, or empty: a P25 hex key is never the 10-digit Hytera width, and
 * an NXDN hex key is 64 digits. Other protocols and types add nothing. */
QString session_args_key_protocol_error(const QString& protocol, const QString& type, const QString& value);
/** Safe, complete validation sentence for the wizard/session rejection UI. */
QString session_args_error_text(SessionArgsError error);

/**
 * @brief Whether a saved system's frequency field parses as a positive MHz value.
 *
 * Strict parse: trailing junk ("851.375M") must fail, because the value is
 * spliced verbatim into the rtl input spec where dsd_parse_freq_hz would read
 * garbage as 0 Hz and the session would come up silently mistuned.
 */
bool session_args_profile_compatible(const QVariantMap& system);
bool session_args_freq_valid(const QString& freqMhz);
/**
 * @brief The Hz a saved system's frequency field tunes, or 0 when session_args_freq_valid() refuses it.
 *
 * The start path's own reading: the trimmed text as "<text>M" through dsd_parse_freq_hz, so "+851.0125",
 * "8.510125e2" and "851.0125004" are all 851012500.
 */
quint32 session_args_freq_hz(const QString& freqMhz);

/**
 * @brief The DSP bandwidth, in kHz, a radio of @p sourceType runs at when asked for @p requestedKhz: the bandwidth its
 * -i spec carries (issue #806).
 *
 * A USB or rtl_tcp radio runs a value it does not select at its 48 kHz default (36 runs at 48). An Airspy runs the
 * nearest one it takes (25 runs at 24; of two as near, the narrower), and the 48 kHz default for 0 or less and for one
 * wider than 72 kHz, as a USB radio does. Any other source has no DSP bandwidth: the request comes back as it is. The
 * one normalization the session's spec, its width checks and the scan list's rate warning share.
 */
int session_args_dsp_bandwidth_khz(const QString& sourceType, int requestedKhz);

/**
 * @brief Whether an analog channel of @p kind and @p widthHz fits the DSP rate a radio of @p sourceType asked for
 * @p requestedKhz runs at, as the engine holds it before the stream opens (issue #806).
 *
 * Every live radio runs at its DSP bandwidth (dsd_input_dsp_rate_for() at session_args_dsp_bandwidth_khz()), an
 * Airspy's capture rate stepped to it exactly, so the width is held to that bandwidth up front on each of them. Any
 * other source runs no channel filter, so it always fits. On a refusal @p why (optional) gets the engine's reason
 * (dsd_analog_width_check_at()).
 */
bool session_args_analog_width_fits(const QString& sourceType, int requestedKhz, int kind, int widthHz, QString* why);

/**
 * @brief Whether a radio source of @p sourceType running at @p bandwidthKhz can filter the AM channel (issue #524).
 *
 * The session's AM channel is the 6 kHz default, and the engine holds it to the radio's DSP bandwidth before the device
 * opens (session_args_analog_width_fits()): at 4 or 6 kHz it refuses to start. Any other source runs no channel filter,
 * so it always fits here. An explicit --am-bandwidth-hz among the extra options is the engine's to check.
 */
bool session_args_am_fits_bandwidth(const QString& sourceType, int bandwidthKhz);

/** @brief The DSP bandwidths, in kHz, that filter the 6 kHz AM channel: "8, 12, 16, 24, 48 or 72". */
QString session_args_am_bandwidth_choices();

/**
 * @brief The DSP bandwidth, in kHz, a system with @p decodeFlag runs at on @p sourceType (issue #803).
 *
 * The bandwidth asked for is the system's own (@p systemKhz above 0), else 72 kHz for TETRA (-fT, which runs only at a
 * multiple of 18 kHz), else the app-wide default @p prefsKhz, run as the radio runs it
 * (session_args_dsp_bandwidth_khz()). The one rule the start check, the wizard's gate and its bandwidth placeholder
 * share.
 */
int session_args_effective_bandwidth_khz(const QString& decodeFlag, const QString& sourceType, int systemKhz,
                                         int prefsKhz);

/**
 * @brief Whether TETRA decodes on a radio of @p sourceType running at @p bandwidthKhz (issue #803).
 *
 * A radio decodes it only where its DSP bandwidth, as the engine runs it (session_args_dsp_bandwidth_khz()), is a
 * TETRA rate (dsd_tetra_dsp_rate_runs(): 72 kHz among the selectable ones). Since issue #806 an Airspy's capture rate
 * is stepped to that bandwidth, so an Airspy is judged as a USB or rtl_tcp radio is. Any other source is TetraNeedsIq's
 * to judge, so it passes here.
 */
bool session_args_tetra_runs_on(const QString& sourceType, int bandwidthKhz);

/**
 * @brief Why TETRA cannot decode on @p sourceType at @p bandwidthKhz, or empty when it can (issue #803).
 *
 * The text is session_args_error_text(SessionArgsError::TetraRate), the one fix on every radio: a 72 kHz bandwidth. A
 * start refused with TetraRate carries it as its "errorText".
 */
QString session_args_tetra_rate_error(const QString& sourceType, int bandwidthKhz);

/**
 * @brief The CLI-shaped argv for @p system, or an empty list with @p error set.
 *
 * Per-system overrides fall back to the app-wide defaults (-1 / empty string
 * mean "no override"; biasTee is -1 follow / 0 off / 1 on). A malformed
 * frequency, PPM or hang time must fail here, not downstream as a silently mistuned or
 * uncorrected session.
 *
 * Issue #924: @p system is first given the app receiver (session_args_apply_app_receiver()), and every refusal of
 * session_args_preflight_error() is made. On a start the receiver replaced, its options (-i and, for an Airspy, every
 * --airspy-* setting) come last, after the decode flag and the system's and the app's extra options, so none of those
 * can choose another input, serial or bias tee; any other start's argv is as before. @p message (optional) gets a
 * refusal's own sentence where it names more than its error text (AirspyFrequency).
 */
QStringList session_args_build(const QVariantMap& system, const SessionArgPrefs& prefs, SessionArgsError* error,
                               QString* message = nullptr, SessionArgsFault* fault = nullptr);

/**
 * @brief @p map with the app receiver @p receiver in place of its own (issue #924): for a radio source (usb, airspy,
 * rtltcp) while @p receiver is set and not damaged, its sourceType, rtlSerial, host, port and airspy settings are the
 * receiver's (the other kinds' cleared), its ppm "" (the app's) and its biasTee -1 (the app's on an RTL kind; an
 * Airspy's is its own bias_tee), and "appReceiver" true marks it replaced; its gain, bandwidth and everything else stay
 * its own. Any other map comes back as it is, and so does one marked already: applying one snapshot twice is applying
 * it once.
 */
QVariantMap session_args_apply_app_receiver(const QVariantMap& map, const AppReceiver& receiver);
/** @brief Whether @p map's start is one @p receiver replaces: a radio source while a receiver is set, a damaged one
 *         included (whose start then refuses, ReceiverDamaged). */
bool session_args_app_receiver_applies(const QVariantMap& map, const AppReceiver& receiver);
/** @brief Whether @p map is one session_args_apply_app_receiver() replaced ("appReceiver" true). */
bool session_args_app_receiver_overridden(const QVariantMap& map);

/**
 * @brief Why @p map cannot start, by the checks a start makes before any USB request (issue #924), or None: on the map
 * with the app receiver applied, a damaged receiver (ReceiverDamaged); on a replaced start, the decode flag, the
 * system's and the app's extra options (ReceiverArgs*, ReceiverOption*); the source (Source), endpoint (Endpoint),
 * serials (RtlSerial, AirspySerial) and Airspy settings (AirspySettings); the frequency, AM and TETRA on the radio it
 * runs on; an Airspy's tuning range for the frequency and every enabled range of a Signal search ("searchRanges",
 * AirspyFrequency, its sentence in @p message). session_args_build() makes every one of them too.
 */
SessionArgsError session_args_preflight_error(const QVariantMap& map, const SessionArgPrefs& prefs,
                                              QString* message = nullptr);
/**
 * @brief Why saved system @p system would not start as it is saved, or empty when it would (issue #962, B6): the whole
 * build (session_args_build()) on its own receiver. The app receiver of @p prefs, which a start puts in place of a
 * radio's, is no part of what is saved, so it is left out (and a map marked "appReceiver" is read as its own fields);
 * every other app-wide default of @p prefs applies. @p system carries its key and profile resolved as a start resolves
 * them (SessionArgsBuilder::savedRowError() does that). The sentence is the start's own: session_args_error_text(),
 * or a refusal's own sentence where the build gives one (AirspyFrequency).
 */
QString session_args_saved_row_error(const QVariantMap& system, const SessionArgPrefs& prefs);
/**
 * @brief Why the options typed for saved system @p system would choose another input than the receiver @p kind
 * ("usb", "rtltcp" or "airspy") a quick receiver edit writes (SavedSystemsModel::updateReceiver()), or an empty map:
 * {field, message}. As an As saved start reads them (typed_input_chosen()): an -i or --iq-replay, or an input that
 * opens no receiver (-r, -fU, -fB, -fP), in its decode flag (field "decodeFlag"), its extra options ("extraArgs") or
 * the app's extra options of @p prefs ("appExtraArgs"), the first field that holds one named; for an Airspy also an
 * --airspy-serial, which would replace the serial chosen. An -i a field ends on counts as that field's though it has
 * no value there: what the start writes after the field would become its value. Options split across the two extra
 * fields, which the start writes one after the other, count as the extra options'. Any other option is left alone.
 */
QVariantMap session_args_receiver_option_conflict(const QVariantMap& system, const QString& kind,
                                                  const SessionArgPrefs& prefs);
/** @brief AirspyFrequency when an enabled range of the Signal search ranges @p ranges reaches outside the 24 to 1700
 *         MHz an Airspy tunes (its sentence, naming the range, in @p message), else None. */
SessionArgsError session_args_airspy_ranges_error(const QVariantList& ranges, QString* message = nullptr);
/** @brief Gate r5z: every Airspy setting a session on @p airspy runs with, as the engine reads it: each known key's
 *         value (app_receiver_airspy_value()), the engine's default (app_receiver_airspy_defaults()) for one left out
 *         (append_airspy_args() writes those, or the decoder takes them), and "serial" upper-cased ("" any, "?" for one
 *         no text names, app_receiver_airspy_serial_text()). */
QVariantMap session_args_effective_airspy(const QVariantMap& airspy);
/** @brief Why a Resume of a paused Signal search over @p ranges cannot run on the session's receiver, @p runningSource
 *         (the one the decoder opened, MetricsModel::radioSource(): its "sourceType"), or empty: on an Airspy, an
 *         enabled range it cannot tune (session_args_airspy_ranges_error()), the sentence Start gives. */
QString session_args_search_resume_error(const QVariantList& ranges, const QVariantMap& runningSource);
/** @brief Why the app's Extra decoder arguments in @p prefs cannot go into a scan session's argv (a scan-wide option
 *         such as -T, -C or -i, a "--" or a missing value, a call recording option), or empty: the refusal Settings'
 *         Extra decoder arguments fixes, which a scan's build gives first. */
QString session_args_scan_extras_error(const SessionArgPrefs& prefs);
/** @brief session_args_preflight_error()'s app receiver checks for scan list @p list's tuner, whose argv carries only
 *         the app's extra options: ReceiverDamaged, ReceiverArgsAppExtras, ReceiverOptionAppExtras, or None. */
SessionArgsError session_args_scan_preflight_error(const QVariantMap& list, const SessionArgPrefs& prefs);
/**
 * @brief Who fixes refusal @p error of start @p system (as session_args_apply_app_receiver() left it) under @p prefs:
 * "receiver" (Settings' Receiver: a damaged choice, and a replaced start's endpoint or serial), "appExtras" (Settings'
 * Extra decoder arguments: the Receiver* refusals of the app's, and an extra-option refusal the app's alone make), or
 * "item" (the system's or list's own editor); empty for None.
 */
QString session_args_error_owner(SessionArgsError error, const QVariantMap& system, const SessionArgPrefs& prefs);
/** @brief The code a start result's "error" names @p error by ("frequency", "endpoint", ...); empty for None. */
QString session_args_error_code(SessionArgsError error);

/**
 * @brief The receiver start map @p map (one session_args_apply_app_receiver() resolved) runs on (issue #924, gate r4
 * R22): {kind, rtlSerial, host, port, airspy} from its own fields, the app-built receiver; a file's "filePath" too.
 * kind is its sourceType; rtlSerial an RTL-SDR's, host and port an rtl_tcp or TCP source's (a UDP source's port),
 * airspy an Airspy's settings, each empty for any other kind. Nothing is read from an argv: an As saved start whose
 * Advanced arguments choose another input is described by its saved row (a documented limit; the decoder judges them).
 */
QVariantMap session_args_receiver_of_map(const QVariantMap& map);

/**
 * @brief The receiver a start of @p target (a saved system's, a scan list's or another start map's) opens, {kind,
 * serial} (issue #924, C3; gate r4 R22): session_args_receiver_of_map() of @p target with the app receiver of @p prefs
 * applied. serial is an RTL-SDR's rtlSerial or an Airspy's serial, empty for "any" and every other kind; a file also
 * gives "filePath". The one answer the USB start gate and auto-start read; on a start or an attachment edge, never a
 * tick.
 */
QVariantMap session_args_start_receiver(const QVariantMap& target, const SessionArgPrefs& prefs);

/** @brief QML-facing wrapper binding the pure builder to the live AppPrefs. */
class SessionArgsBuilder : public QObject {
    Q_OBJECT
    /** @brief Whether the app-wide Extra decoder arguments the builder starts every session with set the analog pause
     *  hold themselves, so Settings' row changes nothing (issue #756); see session_args_extra_sets_pause_hold(). */
    Q_PROPERTY(bool extraArgsSetPauseHold READ extraArgsSetPauseHold NOTIFY extraArgsSetPauseHoldChanged)
    /** @brief The same for the NFM pre-roll (issue #668); see session_args_extra_sets_preroll(). */
    Q_PROPERTY(bool extraArgsSetPreroll READ extraArgsSetPreroll NOTIFY extraArgsSetPrerollChanged)

  public:
    explicit SessionArgsBuilder(const AppPrefs* prefs, QObject* parent = nullptr);
    ~SessionArgsBuilder() override;
    void setSavedSystems(const SavedSystemsModel* systems);

    void
    setDecryptionProfiles(DecryptionProfileProvider* profiles) {
        m_profiles = profiles;
    }

    /** @brief Where start() asks for the session's call recording folder (issue #708); nullptr: nowhere. */
    void
    setRecordingSessions(RecordingSessions* sessions) {
        m_recordingSessions = sessions;
    }

    /**
     * @brief Validate one saved-system field map without returning key-bearing argv.
     * @return {"ok": bool, "error": category, "errorText": sentence}, and for "am-bandwidth" "bandwidthChoices":
     *         session_args_am_bandwidth_choices(). A refusal the system's decryption profile makes ("error"
     *         "encryption") also carries "profileError": the profile's own sentence (DecryptionProfileProvider::
     *         configuration(): a missing key file, a missing profile, one to save again) or the protocol mismatch's,
     *         or, for an argument the profile generated that the decoder's check refuses (issue #1037 B4), "Open this
     *         decryption profile and save it again."; left out when the profile gave none.
     *
     * Issue #1044: the argv is checked as the decoder will check it (SessionArgsError::ExtraStructure, "error"
     * "extra-structure"), as the start would build it: @p kind "saved" adds the saved system's DMR Tier III channels
     * file and, where the start records, a recording folder, both by name only (nothing is written). A structural
     * refusal also carries "field" (session_args_field_name()) and "shortText" (the sentence without the card's
     * instruction, for the site chooser, Signal search and the Listen menu); its "category" is "appExtras" when the
     * app's extra options hold the fault.
     */
    Q_INVOKABLE QVariantMap build(const QVariantMap& system, const QString& kind = QString()) const;
    /**
     * Resolve retained keys and start entirely in C++; adds a non-secret "started" boolean. A refusal carries
     * build()'s fields, "profileError" among them.
     *
     * @p kind is what the start is (issue #708): "saved" for a saved system, which records into its own folder;
     * "explore" or "search" for Explore and Signal search, which share one. The map alone cannot tell: an edited
     * Explore start can carry the uid of the saved system it was copied from. A start with no stop expectation goes
     * through DecoderHost::start().
     */
    Q_INVOKABLE QVariantMap start(const QVariantMap& system, DecoderHost* host, const QString& kind) const;
    /**
     * As start(), for a GPS roam (#786): @p expectedStopGeneration is the host's userStopGeneration() the roam read
     * when its destination began to qualify and @p expectedForegroundEpoch the foregroundEpoch() its switch was decided
     * in, and the start goes to DecoderHost::startWithStopExpectation(), so a user stop or leaving the foreground since
     * then supersedes it. The result also says "superseded": true when the host refused it for that, which is no
     * failure. A negative expectation is a read that failed, never "no expectation": the start is refused before the
     * host is asked, with "error" "stop-generation" and its text.
     */
    Q_INVOKABLE QVariantMap start(const QVariantMap& system, DecoderHost* host, const QString& kind,
                                  qint64 expectedStopGeneration, qint64 expectedForegroundEpoch) const;
    /**
     * @brief Issue #940: "Start and record I/Q": the ordinary start() of saved system @p system, whose argv alone
     * carries `--iq-capture <capturePath> --iq-capture-format auto --iq-capture-max-mb <maxMb>` where the builder puts
     * them. The capture is this call's argument, never state the builder keeps, so no other start can carry it.
     * Refused before the host is asked with "iq-capture-route" for captureRefusal()'s reasons, and with
     * "iq-capture-space" when the capture admission (setCaptureAdmission(); none: every capture is refused) does not
     * take the path just before the host.
     */
    Q_INVOKABLE QVariantMap startRecording(const QVariantMap& system, DecoderHost* host, const QString& capturePath,
                                           int maxMb) const;
    /**
     * @brief Issue #940: why saved system @p system cannot start with an I/Q capture, or empty: on the receiver it
     * would run on (the live app receiver applied), it must be an RTL-SDR, rtl_tcp or Airspy; the system's and the
     * app's extra decoder arguments must both be empty, and the decode flag one the mode picker writes
     * (session_args_recording_decode_flags()). The reason names the field to clear. The checks an ordinary start runs
     * are the caller's (preflightError(), build()).
     */
    Q_INVOKABLE QString captureRefusal(const QVariantMap& system) const;

    /** @brief Issue #940: the last check a capture start runs before the host: "" to start, else the store's code
     *  ("gone", "space", "unknownSpace"). */
    using CaptureAdmission = std::function<QString(const QString& path, int maxMb)>;

    void
    setCaptureAdmission(CaptureAdmission admission) {
        m_captureAdmission = std::move(admission);
    }

    /** @brief Frequency validity for the wizard's step gating; see session_args_freq_valid(). */
    Q_INVOKABLE bool freqValid(const QString& freqMhz) const;

    /** @brief @p map with the live app receiver in place of its own; see session_args_apply_app_receiver(). */
    Q_INVOKABLE QVariantMap withAppReceiver(const QVariantMap& map) const;
    /** @brief Whether the live app receiver replaces @p map's; see session_args_app_receiver_applies(). */
    Q_INVOKABLE bool appReceiverApplies(const QVariantMap& map) const;
    /** @brief {kind, serial} of the receiver @p map's start opens, with the live prefs; see
     *         session_args_start_receiver(). @p scanList is kept for callers: a list map resolves as any other. */
    Q_INVOKABLE QVariantMap startReceiver(const QVariantMap& map, bool scanList = false) const;
    /**
     * @brief Why @p map cannot start, before any USB request (session_args_preflight_error() with the live prefs): {}
     * when it can, else {code, category, message}: the start result's error code, who fixes it
     * (session_args_error_owner(): "receiver", "appExtras" or "item") and the sentence to show; for "am-bandwidth" also
     * bandwidthChoices, as the start result carries them.
     */
    Q_INVOKABLE QVariantMap preflightError(const QVariantMap& map) const;
    /**
     * @brief Why @p system, a row about to be saved, would not start as saved, or empty when it would (issue #962,
     * B6): session_args_saved_row_error() with the live prefs, on the row's own receiver, its key and decryption
     * profile resolved as a start resolves them. A map without "encKeyValue" takes the private key of saved system
     * @p keySourceUid when one is named (the retained key addAll() copies from that row), else of its own "uid". Only
     * the refusal's sentence comes back, never key material: for a profile that cannot be used, the profile's own.
     * The wizard checks each merged row of a per-site batch with it before addAll(); SavedSystemsModel::addSitesLike()
     * checks each row it builds through it.
     */
    Q_INVOKABLE QString savedRowError(const QVariantMap& system, const QString& keySourceUid = QString()) const;
    /** @brief session_args_receiver_option_conflict() with the live prefs: what SavedSystemsModel::updateReceiver()
     *         holds a row to before it switches the row to receiver @p kind. */
    QVariantMap receiverOptionConflict(const QVariantMap& system, const QString& kind) const;
    /** @brief Why a start of @p map as @p kind would be refused before it runs, or empty (issue #1044): the preflight's
     *  refusal (preflightError()), then the build's (build()). For a caller outside QML, GPS roaming's switch. */
    QString startRefusalText(const QVariantMap& map, const QString& kind) const;
    /**
     * @brief The argv build() checks for a start of @p system as @p kind (issue #1044): what the start will hand the
     * host, a saved system's DMR channels file and the recording folder named but nothing written; empty when the build
     * refuses (the refusal in the optional outputs). @p input and @p prefs get what the build ran on.
     */
    QStringList startCandidate(const QVariantMap& system, const QString& kind, SessionArgsError* error = nullptr,
                               QString* profileError = nullptr, SessionArgsFault* fault = nullptr,
                               QVariantMap* input = nullptr, SessionArgPrefs* prefs = nullptr) const;
    /** @brief The endpoint rule's reason, or empty; see session_args_endpoint_error(). */
    Q_INVOKABLE static QString endpointError(const QString& host, const QVariant& port);
    /** @brief Whether @p serial names an Airspy (empty, or 16 hexadecimal digits); app_receiver_airspy_serial_valid(). */
    Q_INVOKABLE static bool airspySerialValid(const QString& serial);
    /** @brief A stored Airspy serial as the text the editors show and save, or null when it needs correcting
     *         (app_receiver_airspy_serial_text()). */
    Q_INVOKABLE static QVariant airspySerialText(const QVariant& serial);
    /** @brief The Airspy settings @p airspy runs with (session_args_effective_airspy()): what a receiver comparison
     *         reads, so a default left out and the same default saved are one receiver. */
    Q_INVOKABLE static QVariantMap effectiveAirspy(const QVariant& airspy);
    /** @brief Airspy setting @p key's @p value as the engine reads it (app_receiver_airspy_value()): a switch is on
     *         exactly when this is "1" (on, yes, true, 1, 01, +1 in any case). The editors show switches by it. */
    Q_INVOKABLE static QString airspyValue(const QString& key, const QVariant& value);

    /** @brief Where a Signal search start's map takes the enabled ranges its Airspy checks ("searchRanges") from when it
     *         carries none: the search model's ranges. */
    void
    setSearchRanges(std::function<QVariantList()> ranges) {
        m_searchRanges = std::move(ranges);
    }

    /**
     * @brief Why AM cannot run on @p sourceType at @p bandwidthKhz (0 or less: the app-wide default), or empty.
     *
     * The wizard's step gating for an AM pick; see session_args_am_fits_bandwidth().
     */
    Q_INVOKABLE QString amBandwidthError(const QString& sourceType, int bandwidthKhz) const;

    /**
     * @brief The DSP bandwidth a system with @p decodeFlag runs at on @p sourceType when it asks for @p bandwidthKhz
     *        (0 or less: none of its own), with the live app-wide default; see session_args_effective_bandwidth_khz().
     *
     * The wizard's bandwidth placeholder: 72 for a blank TETRA field.
     */
    Q_INVOKABLE int effectiveBandwidthKhz(const QString& decodeFlag, const QString& sourceType, int bandwidthKhz) const;

    /**
     * @brief Why a system with @p decodeFlag cannot decode TETRA on @p sourceType at @p bandwidthKhz (0 or less: none
     *        of its own), or empty: always empty unless the flag names -fT.
     *
     * The wizard's step gating for a TETRA pick; see session_args_tetra_rate_error().
     */
    Q_INVOKABLE QString tetraRateError(const QString& decodeFlag, const QString& sourceType, int bandwidthKhz) const;

    /**
     * Safe encryption-only validation; never builds or returns secret argv. A non-empty @p protocol (a profile
     * protocol: p25, nxdn, ...) applies session_args_key_protocol_error() first, as a saved direct profile does.
     */
    Q_INVOKABLE QString keyError(const QString& type, const QString& value, const QString& csvPath, int force,
                                 const QString& protocol = QString()) const;

    bool extraArgsSetPauseHold() const;
    bool extraArgsSetPreroll() const;

  Q_SIGNALS:
    void extraArgsSetPauseHoldChanged();
    void extraArgsSetPrerollChanged();

  private:
    /* @p prefs: the operation's one snapshot, its recording folder set by the caller. @p profileError, when given: the
       sentence of a decryption profile that cannot be used (resolveEncryption()), else cleared. */
    QStringList buildArgs(const QVariantMap& system, const SessionArgPrefs& prefs, SessionArgsError* error,
                          QString* profileError = nullptr, SessionArgsFault* fault = nullptr) const;
    /* @p input with its private key (when it carries no "encKeyValue": saved system @p keySourceUid's, else its own
       uid's) and its decryption profile's configuration; false, with @p error set, when the profile cannot be read.
       @p profileError, when given, is cleared, then set to the profile's own sentence for why it cannot be used
       (empty when the provider gave none). */
    bool resolveEncryption(QVariantMap* input, const QString& keySourceUid, SessionArgsError* error,
                           QString* profileError = nullptr) const;
    /* @p system with the app receiver of @p prefs applied and, for a Signal search, its ranges. */
    QVariantMap resolved(const QVariantMap& system, const SessionArgPrefs& prefs) const;
    /* The start check's verdict for @p system (resolved()): validationResult() with its owner and, for a preflight
       refusal, its own sentence. "profileError": @p profileError (resolveEncryption()'s sentence), or for
       ProfileProtocol and ProfileArguments their text; left out when empty. */
    static QVariantMap verdict(SessionArgsError error, const QVariantMap& system, const SessionArgPrefs& prefs,
                               const QString& profileError = QString(), const SessionArgsFault* fault = nullptr);
    /* Issue #1044: build()'s stand-ins for what a start of @p kind writes before its final build: the saved system's
       DMR Tier III channels file (its path, when it has channels) and the recording folder, so the check judges the
       argv the start will hand the host. */
    void addStartPaths(QVariantMap* input, SessionArgPrefs* prefs, const QString& kind) const;
    /* start()'s build: with the session's call recording folder when @p host can record it (@p recording set, the
       folder's session begun). @p channelsUid: prepareDmrChannels()' answer for a saved system's start, else empty. */
    /* @p prefs: the start's snapshot, given the recording folder its final build ran with. @p profileError: the last
       build's (buildArgs()). */
    QStringList buildForStart(const QVariantMap& system, SessionArgPrefs* prefs, const DecoderHost* host,
                              const QString& kind, SessionArgsError* error, bool* recording, QString* channelsUid,
                              QString* profileError, SessionArgsFault* fault) const;
    /* A saved system's start: @p input with its DMR Tier III channels' file written and named. Writes nothing, and
       drops a file an earlier start left, when it has none. A file that cannot be written names none: the start goes
       on without the channels, and a notice (json_store_post_notice()) says so.
       @return the system's uid when the argv passes its channels or has none to pass, else empty. The start withdraws
       the notice only once that argv goes to the host. */
    QString prepareDmrChannels(QVariantMap* input) const;
    /* The recording session buildForStart() began ends when the start did not happen and no session runs. */
    void endUnstartedRecording(bool recording, bool started, const DecoderHost* host) const;

    struct CaptureStart {
        QString path;
        int maxMb = 0;
    };

    /* Every start: @p expects says whether the expectations are a roam's; @p capture, startRecording()'s. */
    QVariantMap startSession(const QVariantMap& system, DecoderHost* host, const QString& kind, bool expects,
                             qint64 expectedStopGeneration, qint64 expectedForegroundEpoch,
                             const CaptureStart* capture = nullptr) const;
    /* Issue #940: the store's admission of @p capture on a @p built argv just before the host, or empty; a refusal
       ends the unstarted recording session the build began. */
    QVariantMap admitCapture(const CaptureStart* capture, bool built, bool recording, const DecoderHost* host) const;
    /* The decryption profile the started session uses is kept while it runs. */
    void retainProfile(const QVariantMap& system, bool started, const DecoderHost* host) const;
    /* Issue #940: @p capture's refusal for a start of @p input (resolved), or empty with @p prefs given it. */
    QVariantMap takeCapture(const QVariantMap& input, const CaptureStart* capture, SessionArgPrefs* prefs) const;
    const AppPrefs* m_prefs;
    const SavedSystemsModel* m_systems = nullptr;
    DecryptionProfileProvider* m_profiles = nullptr;
    RecordingSessions* m_recordingSessions = nullptr;
    std::function<QVariantList()> m_searchRanges;
    CaptureAdmission m_captureAdmission;
};

} // namespace dsd_qt

#endif /* DSD_NEO_SRC_UI_QT_SESSION_ARGS_H_ */
