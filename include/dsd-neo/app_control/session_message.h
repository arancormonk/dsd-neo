// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Why a session cannot start: the refusals, and the sentence that tells the user of each.
 *
 * A refusal (SessionArgsError) says what is wrong and who mends it; a message says it in words. They are apart because
 * one refusal can have several sentences. A sentence is kept as an id and its arguments, so that each frontend words or
 * translates it itself.
 *
 * C++ only, and nothing but the standard library.
 */
#ifndef DSD_NEO_APP_CONTROL_SESSION_MESSAGE_H
#define DSD_NEO_APP_CONTROL_SESSION_MESSAGE_H

#include <dsd-neo/app_control/session_input.h>
#include <string>
#include <vector>

namespace dsd_session {

/** @brief Why session_args_build() refused; None means the argv is usable. */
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
       (profile_compatible()). */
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
    IqCaptureRequest,
    /* Extra options of an entry of the shared library that take what the program it starts in decides, or read or list
       a config (StartPrefs::library_start). In a desktop window that is WindowOption. */
    HostOption,
    /* The settings could not be read, so nobody knows what the start would have (StartPrefs::settings_unread). */
    SettingsUnread
};

/* The last SessionArgsError value. A value added after it takes its place here and needs its row in session_message.cpp,
 * whose table a static_assert holds to this value. */
constexpr SessionArgsError SessionArgsErrorLast = SessionArgsError::SettingsUnread;

/** @brief The field a refused argv's fault lies in (issue #1044): what the user typed, or the source's other settings. */
enum class SessionArgsField {
    None,
    SystemExtras, /**< the source's own Extra decoder arguments ("extraArgs") */
    AppExtras,    /**< the app's Extra decoder arguments in Settings */
    DecodeFlag,   /**< the source's decode options ("decodeFlag") */
    Item,         /**< another of the source's settings (a stored value the app passes on) */
};

/** @brief Why the decoder refuses built arguments: the field the fault lies in, and the decoder's own sentence, which never
 * holds an argument's text and counts the argument inside that field; empty when it has none for a fault there. */
struct ArgvFault {
    SessionArgsField field = SessionArgsField::None;
    Text detail;
};

/** One for each sentence, which session_message.cpp holds. Those of the refusals come first, by the refusal's name. */
enum class MessageId {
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
    AmNeedsRadio,
    AmBandwidth,
    TetraNeedsIq,
    RecordingMissing,
    CallRecordingOption,
    WindowOption,
    CallRecordingStaticWav,
    CallRecordingNoStorage,
    TetraRate,
    FixedStreamInput,
    ExtraIncomplete,
    RtlSerial,
    Source,
    Endpoint,
    AirspySerial,
    AirspySettings,
    ReceiverDamaged,
    ReceiverOptionDecode,
    ReceiverOptionExtras,
    ReceiverOptionAppExtras,
    ReceiverArgsDecode,
    ReceiverArgsExtras,
    ReceiverArgsAppExtras,
    AirspyFrequency,
    ProfileProtocol,
    ExtraStructure,
    ProfileArguments,
    IqCaptureOption,
    IqCaptureFile,
    IqCaptureRequest,
    HostOption,
    EndpointHost,
    EndpointPort,
    CheckAirspySettings,
    KeyP25Aes,
    KeyNxdnAes,
    AirspyRange,
    ReceiverChosenDecode,
    ReceiverChosenExtras,
    ReceiverChosenAppExtras,
    CaptureNeedsRadio,
    CaptureExtras,
    CaptureAppExtras,
    CaptureDecodeMode,
    IqStreamOption,
    IfAudioOption,
    IqStreamFile,
    IfAudioFile,
    IqCaptureInAppExtras,
    IqCaptureInExtras,
    AppExtrasRefused,
    ExtrasRefused,
    DecodeFlagRefused,
    DecodeFlagUnreadable,
    SettingsRefused,
    TapRetry,
    ClickRetry,
    EditSource,
    ChooseDecodeMode,
    ScanListCount,
    ScanEndpoint,
    ScanTuner,
    ScanTetraRate,
    DifferentReceiver,
    DifferentGain,
    DifferentPpm,
    DifferentBandwidth,
    DifferentBiasTee,
    DifferentAirspy,
    DifferentVoiceOnly,
    DifferentSkipSilent,
    DifferentDwell,
    DifferentHold,
    DifferentTalkgroups,
    DifferentAliases,
    TargetSystemMissing,
    TargetKind,
    TargetDecodeMode,
    TargetExtraArgs,
    TargetRadioSettings,
    TargetTrunking,
    TargetFrequency,
    TargetDuplicate,
    TargetId,
    TargetChannelMap,
    TargetMapNeedsTrunk,
    TargetBandplan,
    TargetPath,
    TargetProfileProtocol,
    TargetVendorProfile,
    TargetSessionKeys,
    TargetKeyType,
    TargetKeyFile,
    TargetKeyMap,
    TargetForcePrivacyOnly,
    TargetForceNone,
    TargetKeyInvalid,
    TargetKeyScope,
    TargetTiming,
    TargetNoModulation,
    TargetModulation,
    TargetGain,
    TargetSquelchRounded,
    TargetAliasesReplaced,
    ScanListSource,
    ScanListEmpty,
    ScanTargetSource,
    ScanDraft,
    ScanListId,
    ScanSideFile,
    ScanFileNone,
    ScanFileGone,
    ScanFileUnreadable,
    ScanFallbackFiles,
    ScanEntryDecryption,
    ScanRejected,
    ReaderSaid,
    ScanEntryPlace,
    ScanNotSaved,
    ScanRateSkip,
    ScanRateSkips,
    ScanEntryRefused,
    LibraryBusy,
    LibraryClash,
    LibraryClashOf,
    LibraryMoved,
    LibraryNowBusy,
    LibraryNowUnreadable,
    LibraryNowNoRoom,
    LibraryNowNoUse,
    LibraryNowRemoved,
    LibraryThere,
    LibraryDeleted,
    LibraryReplaced,
    LibraryInUse,
    LibraryNeeded,
    LibraryNeededByList,
    LibraryNeededByLists,
    LibrarySameId,
    LibraryFileChanged,
    LibraryProfileMissing,
    LibraryProfileUnusable,
    LibraryFull,
    LibraryNotShared,
    LibraryReadOnly,
    LibraryCannotRead,
    LibraryLost,
    LibraryMadeOne,
    LibraryMadeMany,
    LibraryBroughtOne,
    LibraryBroughtMany,
    LibrarySharedNow,
    LibraryImportLeft,
    LibraryImportsLeftFor,
    LibraryImportsLeft,
    LibraryFileStays,
    LibraryFilesStay,
    LibraryConfigVariable,
    LibraryElsewhere,
    LibraryOldElsewhere,
    LibraryStoreDamaged,
    LibraryStoreGone,
    LibrarySomeLost,
    LibraryImportListDamaged,
    LibraryLossesUnknown,
    LibraryBeganEmpty,
    LibraryOwnersNotNow,
    LibraryOwnersNoLock,
    LibraryOwnersSeveral,
    LibraryOwnersUntold,
    LibraryOwnersLost,
    LibraryAccept,
    LibraryAcceptOthers,
    LibraryAcceptLimit,
    LibraryAcceptFolder,
    LibraryNoneYet,
    LibraryRemoved,
    LibraryUnavailable,
    LibraryWindowFirst,
    LibraryWindowRestore,
    LibraryOthersRun,
    LibraryOtherOwner,
    LibraryNoneUnreadable,
    LibraryNoneUnwritable,
    LibraryNoneNoFolder,
    LibraryNoneNoRoom,
    LibraryNoneTooMany,
    LibraryNoneTooLarge,
    LibraryOwnRestore,
    LibraryOwnOthersRun,
    LibraryOwnNoRoom,
    LibraryOwnTooMany,
    LibraryOwnNoUse,
    LibraryOwnTooLarge,
    LibraryOwnNoFolder,
    LibraryOwnUntilThen,
    LibraryMaybeSaved,
    LibraryFailed,
    LibraryOldChange,
    LibraryOldChangeNoRoom,
    LibraryStartChanged,
    LibraryStartUnprotected,
    ProfileMissing,
    ProfileSaveAgain,
    ProfileKeyFile,
    SiteAvoided,
    LibraryStartBusy,
    LibraryStartUnreadable,
    LibraryStartFailed
};

/* The last MessageId value, which holds the table of sentences to the enum as SessionArgsErrorLast does its own. */
constexpr MessageId MessageIdLast = MessageId::LibraryStartFailed;

/** A sentence and what its %1, %2 and so on stand for. */
struct Message {
    MessageId id = MessageId::None;
    std::vector<Text> args;
};

/** @brief The English sentence of @p id in UTF-8, its arguments still as %1 and so on; "" for None. */
const char* message_source(MessageId id);

/**
 * @brief The UTF-8 sentence @p source (message_source(), or a frontend's own wording of it) with @p args in it.
 *
 * They go in at once, so one that holds "%1" itself, such as a system's name, stays as it is.
 */
Text message_text(const char* source, const std::vector<Text>& args);

/** @brief The sentence @p error has unless a rule gives a closer one; None for None. */
Message error_message(SessionArgsError error);

/** @brief What the decoder refuses in a start of the source called @p name: the field of @p fault, and its reason. */
Message structure_message(const ArgvFault& fault, const Text& name);

/** @brief What to do about @p fault, the sentence after structure_message()'s. @p computer: on one a button is clicked,
 * on a phone it is tapped. */
MessageId structure_advice(const ArgvFault& fault, bool computer);

/** @brief The name a start result gives @p field ("systemExtras", "appExtras", "decodeFlag", "item"); "" for None. */
const char* field_name(SessionArgsField field);

/** @brief The code a start result names @p error by ("frequency", "endpoint"); "" for None. The refusals of a key and of
 * a decryption profile share "encryption". */
const char* error_code(SessionArgsError error);

} // namespace dsd_session

#endif /* DSD_NEO_APP_CONTROL_SESSION_MESSAGE_H */
