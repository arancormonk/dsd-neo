// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <string>
#include <vector>

#include "text_rules.h"

namespace dsd_session {

namespace {

struct MessageRow {
    MessageId id;
    const char* source;
};

/* One row per MessageId value, in the enum's order, so a value is its row's index. */
constexpr MessageRow kMessages[] = {
    {MessageId::None, ""},
    {MessageId::Frequency, "Enter a frequency from 0.000001 to 4294.967295 MHz"},
    {MessageId::Ppm, "Enter a whole number for PPM."},
    {MessageId::Hangtime, "Enter hang time in seconds from 0 to 30."},
    {MessageId::KeyType, "Choose one encryption key type."},
    {MessageId::KeyBasic, "Enter a basic key from 0 to 255."},
    {MessageId::KeyHex, "Enter 10, 32, or 64 hexadecimal digits."},
    {MessageId::KeyRc4, "Enter 1 to 16 hexadecimal digits."},
    {MessageId::KeyScrambler, "Enter a scrambler key from 0 to 32767."},
    {MessageId::KeyM17Scrambler, "Enter a nonzero M17 seed with 2, 4, or 6 hex digits."},
    {MessageId::KeyM17Aes,
     "Enter an M17 AES key with 32, 48, or 64 hex digits; an all-zero key is unavailable to the decoder."},
    {MessageId::KeyConflict, "Choose either a direct key or a key CSV file."},
    {MessageId::ForceKey, "Choose force key mode 0, 1, or 2."},
    {MessageId::UnsafeOption, "Extra options contain a prohibited option or grouped short options. Remove prohibited "
                              "options and write each short option separately."},
    {MessageId::AmNeedsRadio, "AM needs a radio source (USB dongle, Airspy or RTL-TCP): network and file audio arrives "
                              "already demodulated. Choose a radio source, or another decode mode."},
    /* %1: am_bandwidth_choices(). */
    {MessageId::AmBandwidth, "AM needs a bandwidth of 8 kHz or more: its 6 kHz channel does not fit a narrower one. "
                             "Set the bandwidth to %1 kHz, or choose another decode mode."},
    {MessageId::TetraNeedsIq,
     "TETRA needs a radio source (USB dongle, Airspy or RTL-TCP), or a symbol capture (.bin) file: network audio and "
     "audio files arrive already demodulated. Choose a radio source, or another decode mode."},
    {MessageId::RecordingMissing,
     "This system's recording is missing. Edit the system and choose its recording again."},
    {MessageId::CallRecordingOption,
     "The app decides where call recordings are saved and when they are deleted. Remove -7, --wav-journal and "
     "--rdio-api-delete-after-upload from the extra decoder arguments."},
    {MessageId::WindowOption,
     "On a desktop the app sets the display (-N, --frontend), the sound output (-o) and the settings file (--config, "
     "--profile) itself, serves no control API (--api), and can't run options that only print or ask something (such "
     "as -h, -O, --rtl-list or --interactive-setup). Remove them from the extra decoder arguments."},
    {MessageId::CallRecordingStaticWav,
     "The -w option records to one file and can't run while Record calls is on. Remove it from the extra decoder "
     "arguments, or turn off Record calls in Settings."},
    {MessageId::CallRecordingNoStorage, "There's no storage for call recordings right now, so -P can't record. Remove "
                                        "it from the extra decoder arguments to listen without recording."},
    {MessageId::TetraRate, "TETRA needs a bandwidth of 72 kHz: no other bandwidth decodes it. Set the bandwidth to 72 "
                           "kHz, or choose another decode mode."},
    {MessageId::FixedStreamInput, "A saved system can't start an I/Q stream or IF audio input. Run dsd-neo from the "
                                  "command line, or remove that input from the system."},
    {MessageId::ExtraIncomplete, "The extra decoder arguments contain \"--\" or end with an option that needs a value. "
                                 "Remove the \"--\", or give the option its value."},
    {MessageId::RtlSerial,
     "Enter an RTL-SDR serial of up to 127 printable ASCII characters, with no : or \" and no space at either end."},
    {MessageId::Source, "This system's source is not one the app knows. Edit it."},
    {MessageId::Endpoint, "Enter a host name or IPv4 address, and a port from 1 to 65535."},
    {MessageId::AirspySerial, "Enter an Airspy serial of 16 hexadecimal digits, or leave it empty for any Airspy."},
    {MessageId::AirspySettings, "This system's Airspy settings are outside what an Airspy takes (a sample rate from "
                                "225000 to 10000000, or auto). Edit its source to correct them."},
    {MessageId::ReceiverDamaged,
     "The receiver chosen in Settings can't be read. Choose it again in Settings, or set Receiver to As saved."},
    {MessageId::ReceiverOptionDecode,
     "This system's decode mode chooses another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the app "
     "receiver. Choose another decode mode, or set Receiver to As saved in Settings."},
    {MessageId::ReceiverOptionExtras,
     "This system's Advanced arguments choose another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on the "
     "app receiver. Remove it, or set Receiver to As saved in Settings."},
    {MessageId::ReceiverOptionAppExtras,
     "The app's Extra decoder arguments choose another input (-r, --iq-replay, -fU, -fB or -fP), which can't run on "
     "the app receiver. Remove it in Settings, or set Receiver to As saved."},
    {MessageId::ReceiverArgsDecode,
     "This system's decode mode contains \"--\", a word that is no option, or an option without its value, so the app "
     "receiver can't apply. Choose another decode mode, or set Receiver to As saved in Settings."},
    {MessageId::ReceiverArgsExtras,
     "This system's Advanced arguments contain \"--\", a word that is no option, or an option without its value, so "
     "the app receiver can't apply. Fix them, or set Receiver to As saved in Settings."},
    {MessageId::ReceiverArgsAppExtras,
     "The app's Extra decoder arguments contain \"--\", a word that is no option, or an option without its value, so "
     "the app receiver can't apply. Fix them in Settings, or set Receiver to As saved."},
    {MessageId::AirspyFrequency,
     "An Airspy tunes 24 to 1700 MHz. Choose another receiver, or a frequency in that range."},
    {MessageId::ProfileProtocol,
     "The decryption profile is for another protocol. Choose a profile for this system's protocol."},
    {MessageId::ExtraStructure, "The decoder refuses these arguments as written: an option where a value belongs, an "
                                "unknown option, or a word that is no option. Correct the extra decoder arguments."},
    {MessageId::ProfileArguments, "Open this decryption profile and save it again."},
    {MessageId::IqCaptureOption,
     "The app decides where I/Q captures are saved and how large they get. Remove --iq-capture, --iq-capture-format "
     "and --iq-capture-max-mb from the extra decoder arguments, and use Start and record I/Q in the system's More menu "
     "on Listen instead."},
    {MessageId::IqCaptureFile,
     "This system's input is an I/Q capture, which a File source can't play: it would be read as audio. Edit the "
     "system and choose an audio or symbol recording (.wav, .bin), or replay the capture with --iq-replay."},
    {MessageId::IqCaptureRequest, "The I/Q capture could not be set up. Try Start and record I/Q again."},
    {MessageId::HostOption,
     "The program sets the display (-N, --frontend), the sound output (-o), the settings file (--config, --profile) "
     "and "
     "the control API (--api) itself, and a saved system can't run options that only print or ask something (such as "
     "-h, -O, --list-profiles or --interactive-setup). Remove them from the extra decoder arguments."},
    {MessageId::EndpointHost, "Enter a host name or IPv4 address."},
    {MessageId::EndpointPort, "Enter a port from 1 to 65535."},
    {MessageId::CheckAirspySettings, "Check the Airspy settings."},
    {MessageId::KeyP25Aes, "P25 AES needs 32 or 64 hex digits."},
    {MessageId::KeyNxdnAes, "NXDN AES needs 64 hex digits."},
    /* %1: what asks for the frequency, and the frequency. */
    {MessageId::AirspyRange,
     "%1 is outside the 24 to 1700 MHz an Airspy tunes. Choose another receiver, or a frequency in that range."},
    {MessageId::ReceiverChosenDecode, "This site's decode options choose the receiver. Edit the site to change it."},
    {MessageId::ReceiverChosenExtras, "This site's extra options choose the receiver. Edit the site to change it."},
    {MessageId::ReceiverChosenAppExtras,
     "The extra options in Settings choose the receiver. Remove them there to change it here."},
    {MessageId::CaptureNeedsRadio, "Record I/Q needs a system on an RTL-SDR, rtl_tcp or Airspy receiver."},
    {MessageId::CaptureExtras, "To record I/Q, clear this system's Extra decoder arguments (Edit, then Advanced)."},
    {MessageId::CaptureAppExtras, "To record I/Q, clear the Extra decoder arguments in Settings."},
    {MessageId::CaptureDecodeMode,
     "To record I/Q, choose one of the decode modes for this system (Edit, then Decode)."},
    {MessageId::IqStreamOption,
     "An I/Q stream input is not available from saved systems yet. Run dsd-neo from the command line, or remove the -i "
     "option from the extra decoder arguments."},
    {MessageId::IfAudioOption,
     "An IF audio input is not available from saved systems. Run dsd-neo from the command line, or remove the -i "
     "option from the extra decoder arguments."},
    {MessageId::IqStreamFile,
     "This system's file path names an I/Q stream (iqtcp: or iqudp:), not a recording. Edit the system and choose a "
     "recording, or run dsd-neo from the command line."},
    {MessageId::IfAudioFile, "This system's file path names an IF audio input (ifaudio:), not a recording. Edit the "
                             "system and choose a recording, or run dsd-neo from the command line."},
    {MessageId::IqCaptureInAppExtras,
     "The Extra decoder arguments in Settings choose an I/Q capture as the input, which -i reads as audio. Remove that "
     "-i in Settings, or replay the capture with --iq-replay."},
    {MessageId::IqCaptureInExtras,
     "This system's Extra decoder arguments choose an I/Q capture as the input, which -i reads as audio. Edit the "
     "system and remove or replace that -i, or replay the capture with --iq-replay."},
    /* %1, or %2 after the name of the source: ": " and the decoder's reason, or nothing. */
    {MessageId::AppExtrasRefused, "The Extra decoder arguments in Settings were refused%1."},
    {MessageId::ExtrasRefused, "%1 has Extra decoder arguments the decoder refuses%2."},
    {MessageId::DecodeFlagRefused, "%1 has decode options the decoder refuses%2."},
    {MessageId::DecodeFlagUnreadable, "%1 has decode options the decoder cannot read as written."},
    {MessageId::SettingsRefused, "%1 has settings the decoder refuses%2."},
    {MessageId::TapRetry, "Edit them, then tap Retry."},
    {MessageId::ClickRetry, "Edit them, then click Retry."},
    {MessageId::EditSource, "Edit the source to correct them."},
    {MessageId::ChooseDecodeMode, "Choose its decode mode again in the source's editor."},
    /* %1: the most lists one session takes. */
    {MessageId::ScanListCount, "Scan from 1 to %1 lists at once."},
    {MessageId::ScanEndpoint, "Enter an RTL-TCP host and port from 1 to 65535."},
    {MessageId::ScanTuner,
     "Enter whole-number tuner settings: gain -1..49, bandwidth -1 or nonnegative, bias tee -1..1."},
    {MessageId::ScanTetraRate,
     "This scan has TETRA DMO targets, which decode only at a bandwidth of 72 kHz. Set this list's bandwidth to 72 kHz "
     "or App default, or remove the TETRA DMO targets."},
    {MessageId::DifferentReceiver, "Different radio source"},
    {MessageId::DifferentGain, "Different gain"},
    {MessageId::DifferentPpm, "Different PPM correction"},
    {MessageId::DifferentBandwidth, "Different bandwidth"},
    {MessageId::DifferentBiasTee, "Different bias tee"},
    {MessageId::DifferentAirspy, "Different Airspy settings"},
    {MessageId::DifferentVoiceOnly, "Different voice-only setting"},
    {MessageId::DifferentSkipSilent, "Different skip-silent setting"},
    {MessageId::DifferentDwell, "Different default dwell"},
    {MessageId::DifferentHold, "Different default hold"},
    {MessageId::DifferentTalkgroups, "Different fallback talkgroups"},
    {MessageId::DifferentAliases, "Different source aliases"},
    /* About one target; ScanNote says whose. %1: the protocol, or "Analog". */
    {MessageId::TargetSystemMissing, "A saved system in this list no longer exists."},
    {MessageId::TargetKind, "Choose a saved system or a frequency entry."},
    {MessageId::TargetDecodeMode, "This decode mode cannot be used in a scan list."},
    {MessageId::TargetExtraArgs, "This saved system has standalone Extra arguments. Remove them to use it in a manual "
                                 "list, or import a target CSV with supported switches in its options column."},
    {MessageId::TargetRadioSettings, "This saved system has invalid Radio settings."},
    {MessageId::TargetTrunking, "%1 entries are conventional only; turn trunking off for this saved system."},
    {MessageId::TargetFrequency, "Enter a valid frequency in MHz."},
    {MessageId::TargetDuplicate, "Duplicate target type and frequency."},
    {MessageId::TargetId, "Entry IDs must be unique letters, digits, underscores or hyphens (1..63)."},
    {MessageId::TargetChannelMap, "%1 entries take no channel map; remove it from this saved system."},
    {MessageId::TargetMapNeedsTrunk, "remove the channel map or use a trunked type"},
    {MessageId::TargetBandplan, "A P25 band plan requires a P25 trunked type."},
    {MessageId::TargetPath, "CSV paths cannot contain comma, quote, CR or LF."},
    {MessageId::TargetProfileProtocol, "The decryption profile protocol does not match this scan entry."},
    {MessageId::TargetVendorProfile,
     "Vendor keystream profiles require a standalone session; scan restoration is unavailable."},
    {MessageId::TargetSessionKeys,
     "%1 entries use the session's keys, never their own. Remove the key or decryption profile from this saved system, "
     "or set the key in the app's decoder options."},
    /* %2: the key it has. %3: those it could have, "a scrambler key". */
    {MessageId::TargetKeyType, "%1 entries take no %2 key, only %3. Choose another key type for this saved system or "
                               "its decryption profile."},
    {MessageId::TargetKeyFile,
     "%1 entries take no key file. Remove it from this saved system or its decryption profile."},
    {MessageId::TargetKeyMap,
     "%1 entries take no DMR talkgroup key map. Remove it from this saved system's decryption profile."},
    {MessageId::TargetForcePrivacyOnly,
     "%1 entries take privacy forcing only, not an algorithm fallback. Change the Force key setting of this saved "
     "system or its decryption profile."},
    {MessageId::TargetForceNone, "%1 entries take no forcing. Change the Force key setting of this saved system or its "
                                 "decryption profile."},
    {MessageId::TargetKeyInvalid, "Invalid direct key shape for the selected type."},
    {MessageId::TargetKeyScope, "This key type cannot be scoped in a scan list."},
    {MessageId::TargetTiming, "Dwell and hold must be 250..600000 ms, or 0 to inherit."},
    {MessageId::TargetNoModulation,
     "%1 entries take no modulation: clear the modulation saved in this system's Radio settings."},
    {MessageId::TargetModulation, "Choose c4fm, cqpsk or gfsk modulation."},
    {MessageId::TargetGain, "Gain must be 0..49 dB, or -1 to inherit."},
    /* %1: a number of dB. */
    {MessageId::TargetSquelchRounded, "the saved squelch level runs as %1 dB in the scan list."},
    {MessageId::TargetAliasesReplaced, "the list's source aliases replace this system's source aliases."},
    {MessageId::ScanListSource, "Choose RTL USB, Airspy or RTL-TCP for the scan list."},
    {MessageId::ScanListEmpty, "Enable at least one scan-list entry."},
    /* Why a list cannot start, whatever its targets are (<dsd-neo/app_control/scan_start.h>). */
    {MessageId::ScanTargetSource, "Choose either manual entries or an imported target CSV."},
    {MessageId::ScanDraft, "This scan list is a draft. Edit and save it before listening."},
    {MessageId::ScanListId, "Invalid scan-list ID."},
    {MessageId::ScanSideFile, "A CSV file is missing or unreadable. Select an existing imported CSV."},
    {MessageId::ScanFileNone, "Choose a target CSV for this list: import one, or select one you imported before."},
    {MessageId::ScanFileGone,
     "The selected target CSV is unavailable. Import it again or select another imported target CSV."},
    /* %1: the name of the import. */
    {MessageId::ScanFileUnreadable, "%1 cannot be read."},
    {MessageId::ScanFallbackFiles, "The list's fallback talkgroup or source-alias CSV is missing or invalid."},
    {MessageId::ScanEntryDecryption, "Choose an inherited profile, a selected profile, or no keys for this entry."},
    /* %1: what the decoder's reader says of the targets. */
    {MessageId::ScanRejected, "Scan list rejected: %1"},
    /* What the decoder's reader says of a file that was imported, alone. */
    {MessageId::ReaderSaid, "%1"},
    /* Who an entry is that has no name and no frequency. %1: its place in the list, from 1 on. */
    {MessageId::ScanEntryPlace, "Entry number %1"},
    {MessageId::ScanNotSaved, "Cannot save the scan-list CSV."},
    /* %1: the first target and why. %2: how many more. */
    {MessageId::ScanRateSkip, "Skipped at every visit at this bandwidth: %1."},
    {MessageId::ScanRateSkips, "Skipped at every visit at this bandwidth: %1 (and %2 more)."},
    /* %1: the entry. %2: the sentence about it. */
    {MessageId::ScanEntryRefused, "%1 cannot be scanned: %2"},
    /* What became of a change of the lists that the programs share (library_said()). */
    {MessageId::LibraryBusy, "Another program is using your lists right now. Nothing was changed. Try again."},
    {MessageId::LibraryClash, "Another program changed this too. Nothing was changed here."},
    /* %1: clash_words(), with commas. */
    {MessageId::LibraryClashOf, "Another program changed this too: %1."},
    {MessageId::LibraryMoved,
     "Your lists have changed meanwhile. Nothing was changed here. Look again, then repeat it."},
    /* Why there are no lists now, beside a button that tries again (unavailable_said()). %1: a file or a folder. */
    {MessageId::LibraryNowBusy, "Another DSD-neo is busy with the lists."},
    {MessageId::LibraryNowUnreadable, "%1 cannot be read now."},
    {MessageId::LibraryNowNoRoom, "There is no room left on the disk. Make some, then try again."},
    {MessageId::LibraryNowNoUse, "DSD-neo cannot use %1. Look whether it may write there, then try again."},
    {MessageId::LibraryNowRemoved, "Your saved lists were removed. Close DSD-neo and open it again to begin new ones."},
    {MessageId::LibraryThere, "It is in your list already, perhaps with other values."},
    {MessageId::LibraryDeleted, "This was removed meanwhile."},
    {MessageId::LibraryReplaced, "Your lists were replaced. Nothing was changed. Choose again."},
    /* %1: dsd_managed_refusal(). */
    {MessageId::LibraryInUse, "Nothing was changed: it is %1."},
    {MessageId::LibraryNeeded, "Nothing was changed: a saved system or a scan list uses it."},
    /* %1: the saved system. %2: the scan list, or how many. */
    {MessageId::LibraryNeededByList,
     "The scan list %2 uses %1. It cannot start until %1 is taken out of it or switched off there."},
    {MessageId::LibraryNeededByLists,
     "%2 scan lists use %1. They cannot start until %1 is taken out of them or switched off there."},
    {MessageId::LibrarySameId, "Two decryption profiles have the same id. Nothing was removed."},
    {MessageId::LibraryFileChanged, "A file is not as it was when it was picked. Nothing was changed. Pick it again."},
    {MessageId::LibraryProfileMissing, "The decryption profile is not there any more. Choose another one."},
    {MessageId::LibraryProfileUnusable,
     "Nothing was changed: the decryption profile cannot be used like this. Open it and save it again."},
    /* %1: how many there can be. */
    {MessageId::LibraryFull, "There can be %1 shortcuts. Remove one first."},
    {MessageId::LibraryNotShared, "The lists that the programs share are not there."},
    {MessageId::LibraryReadOnly, "Your lists can be read, but not changed now. The log says why."},
    {MessageId::LibraryCannotRead, "Your lists cannot be read now. Nothing was changed."},
    {MessageId::LibraryLost, "Some of your lists were lost, so it cannot be told who uses this. Nothing was changed."},
    /* What the programs say once about the library (library_notices.h). %1: how many. */
    {MessageId::LibraryMadeOne, "1 saved system was made of your import."},
    {MessageId::LibraryMadeMany, "%1 saved systems were made of your imports."},
    {MessageId::LibraryBroughtOne, "1 saved system came from the terminal."},
    {MessageId::LibraryBroughtMany, "%1 saved systems came from the terminal."},
    {MessageId::LibrarySharedNow, "Both programs use the same lists and settings now."},
    /* %1: left_out_reason(). */
    {MessageId::LibraryImportLeft, "1 import could not become a saved system: %1."},
    /* %1: how many. %2: left_out_reason(). */
    {MessageId::LibraryImportsLeftFor, "%1 imports could not become saved systems: %2."},
    {MessageId::LibraryImportsLeft, "%1 imports could not become saved systems."},
    {MessageId::LibraryFileStays, "1 imported file was left where it was."},
    {MessageId::LibraryFilesStay, "%1 imported files were left where they were."},
    {MessageId::LibraryConfigVariable,
     "Saved systems use the settings shown here now. Check recording and upload before listening."},
    /* %1, %2: config folders. */
    {MessageId::LibraryElsewhere, "These are the lists in %1. Those in %2 were left as they are."},
    {MessageId::LibraryOldElsewhere, "These are the lists in %1. Older ones of the window were left as they are."},
    /* %1: "saved systems", "scan lists", "decryption profiles" or "settings". */
    {MessageId::LibraryStoreDamaged, "Some of your %1 could not be read. The file is kept."},
    {MessageId::LibraryStoreGone, "Your %1 could not be found. You can restore a backup."},
    {MessageId::LibrarySomeLost, "Some of your lists were lost or repaired. Look at what was left out."},
    {MessageId::LibraryImportListDamaged, "Your list of imported files could not be read. The file is kept."},
    {MessageId::LibraryLossesUnknown, "It cannot be told any more what your lists lost before."},
    {MessageId::LibraryBeganEmpty,
     "Your saved lists could not be found, so new ones were begun. You can restore a backup."},
    /* Why nothing is removed that seems to belong to nobody (owners_said()). */
    {MessageId::LibraryOwnersNotNow, "Nothing is cleaned up now: your lists cannot be read at the moment."},
    {MessageId::LibraryOwnersNoLock, "Nothing is cleaned up: other programs cannot be kept out meanwhile."},
    {MessageId::LibraryOwnersSeveral, "Nothing is cleaned up: this folder is used with other lists too."},
    {MessageId::LibraryOwnersUntold, "Nothing is cleaned up: it cannot be told whose files these are."},
    {MessageId::LibraryOwnersLost, "Nothing is cleaned up until you have seen what was lost."},
    {MessageId::LibraryAccept,
     "Old recordings, copies and talkgroups of systems that are not here will be cleaned up again."},
    {MessageId::LibraryAcceptOthers, "The recordings' folder is then for these lists, and no more for those in %1."},
    {MessageId::LibraryAcceptLimit,
     "No storage limit for recordings is set any more. Set one to have old recordings removed again."},
    {MessageId::LibraryAcceptFolder, "Your lists are settled. Press it again for the recordings' folder."},
    /* Why a program works on no shared lists (lists_said()). */
    {MessageId::LibraryNoneYet, "There is no shared list of saved systems yet."},
    {MessageId::LibraryRemoved, "Your saved lists were removed. \"dsd-neo --systems\" begins new ones."},
    {MessageId::LibraryUnavailable, "Saved lists are unavailable. Try again."},
    {MessageId::LibraryWindowFirst, "The desktop window has to bring your saved data here first. Close every DSD-neo "
                                    "terminal and open the window once."},
    {MessageId::LibraryWindowRestore,
     "A restore in the desktop window is not finished. Close every DSD-neo terminal and open the window once."},
    {MessageId::LibraryOthersRun, "Another DSD-neo is running. Close it and start this again to share your lists."},
    /* %1: a file or a folder. */
    {MessageId::LibraryOtherOwner, "%1 belongs to another user, so nothing is shared there."},
    {MessageId::LibraryNoneUnreadable, "%1 cannot be read, so each program keeps its own lists."},
    {MessageId::LibraryNoneUnwritable, "%1 cannot be written, so each program keeps its own lists."},
    {MessageId::LibraryNoneNoFolder, "There is no folder for shared lists, so each program keeps its own lists."},
    {MessageId::LibraryNoneNoRoom, "The disk is full, so each program keeps its own lists."},
    {MessageId::LibraryNoneTooMany, "There are too many imported files to share, so each program keeps its own lists."},
    {MessageId::LibraryNoneTooLarge, "%1 is too large to share, so each program keeps its own lists."},
    /* The same in the window, where it stands for the whole run: what was found as it opened (own_lists_said()).
       %1: a file or a folder. */
    {MessageId::LibraryOwnRestore,
     "A restore was still waiting when this window opened. Close DSD-neo and open it again "
     "to share your lists with the terminal program."},
    {MessageId::LibraryOwnOthersRun,
     "Another DSD-neo was using your lists. Close it, then open this window again to share them."},
    {MessageId::LibraryOwnNoRoom,
     "There was not enough room on the disk to share your lists. Free some space, then open DSD-neo again."},
    {MessageId::LibraryOwnTooMany,
     "There were too many imported files to share. Remove those that you do not need, then open DSD-neo again."},
    {MessageId::LibraryOwnNoUse, "%1 could not be used to share your lists. Look whether DSD-neo may read and write "
                                 "there, then open it again."},
    {MessageId::LibraryOwnTooLarge, "%1 could not be read whole, so it is not shared."},
    {MessageId::LibraryOwnNoFolder, "No folder was found for shared lists, so each program keeps its own."},
    {MessageId::LibraryOwnUntilThen, "Until then each program keeps its own lists."},
    {MessageId::LibraryMaybeSaved,
     "The system reported an error, and it cannot be told whether this was saved. Look before you save it again."},
    {MessageId::LibraryFailed, "It was not saved. The log says why."},
    /* Why a program's own lists were not changed (old_change_said()). */
    {MessageId::LibraryOldChange, "This was not saved. Start DSD-neo again: your lists may be shared now."},
    {MessageId::LibraryOldChangeNoRoom, "This was not saved. Free some space and try again."},
    {MessageId::LibraryStartChanged, "It was changed meanwhile. Start it again."},
    /* %1: dsd_managed_refusal(), after dsd_managed_session_begin(). */
    {MessageId::LibraryStartUnprotected, "It cannot start now: your files are %1."},
    /* Why a start cannot use the decryption profile of its system (ProfileRefusal). */
    {MessageId::ProfileMissing, "The decryption profile is missing. Select another profile."},
    {MessageId::ProfileSaveAgain, "Open this decryption profile and save it again."},
    {MessageId::ProfileKeyFile,
     "A profile file is missing or cannot be read. Edit the profile and reselect its key source."},
    /* %1: the saved system. */
    {MessageId::SiteAvoided, "\xE2\x80\x9C%1\xE2\x80\x9D is avoided. Remove the avoid in its site list to start it."},
    {MessageId::LibraryStartBusy, "It cannot start: another program is using your lists right now. Try again."},
    {MessageId::LibraryStartUnreadable, "It cannot start: your lists cannot be read now. The log says why."},
    {MessageId::LibraryStartFailed, "It cannot start now. The log says why."},
};

struct ErrorRow {
    SessionArgsError error;
    MessageId message;
    const char* code;
};

/* One row per SessionArgsError value, in the enum's order. */
constexpr ErrorRow kErrors[] = {
    {SessionArgsError::None, MessageId::None, ""},
    {SessionArgsError::Frequency, MessageId::Frequency, "frequency"},
    {SessionArgsError::Ppm, MessageId::Ppm, "ppm"},
    {SessionArgsError::Hangtime, MessageId::Hangtime, "hangtime"},
    {SessionArgsError::KeyType, MessageId::KeyType, "encryption"},
    {SessionArgsError::KeyBasic, MessageId::KeyBasic, "encryption"},
    {SessionArgsError::KeyHex, MessageId::KeyHex, "encryption"},
    {SessionArgsError::KeyRc4, MessageId::KeyRc4, "encryption"},
    {SessionArgsError::KeyScrambler, MessageId::KeyScrambler, "encryption"},
    {SessionArgsError::KeyM17Scrambler, MessageId::KeyM17Scrambler, "encryption"},
    {SessionArgsError::KeyM17Aes, MessageId::KeyM17Aes, "encryption"},
    {SessionArgsError::KeyConflict, MessageId::KeyConflict, "encryption"},
    {SessionArgsError::ForceKey, MessageId::ForceKey, "encryption"},
    {SessionArgsError::UnsafeOption, MessageId::UnsafeOption, "unsafe-option"},
    {SessionArgsError::AmNeedsRadio, MessageId::AmNeedsRadio, "am-needs-radio"},
    {SessionArgsError::AmBandwidth, MessageId::AmBandwidth, "am-bandwidth"},
    {SessionArgsError::TetraNeedsIq, MessageId::TetraNeedsIq, "tetra-needs-iq"},
    {SessionArgsError::RecordingMissing, MessageId::RecordingMissing, "recording-missing"},
    {SessionArgsError::CallRecordingOption, MessageId::CallRecordingOption, "call-recording-option"},
    {SessionArgsError::WindowOption, MessageId::WindowOption, "window-option"},
    {SessionArgsError::CallRecordingStaticWav, MessageId::CallRecordingStaticWav, "call-recording-static-wav"},
    {SessionArgsError::CallRecordingNoStorage, MessageId::CallRecordingNoStorage, "call-recording-option"},
    {SessionArgsError::TetraRate, MessageId::TetraRate, "tetra-rate"},
    {SessionArgsError::FixedStreamInput, MessageId::FixedStreamInput, "fixed-stream-input"},
    {SessionArgsError::ExtraIncomplete, MessageId::ExtraIncomplete, "extra-incomplete"},
    {SessionArgsError::RtlSerial, MessageId::RtlSerial, "rtl-serial"},
    {SessionArgsError::Source, MessageId::Source, "source"},
    {SessionArgsError::Endpoint, MessageId::Endpoint, "endpoint"},
    {SessionArgsError::AirspySerial, MessageId::AirspySerial, "airspy-serial"},
    {SessionArgsError::AirspySettings, MessageId::AirspySettings, "airspy-settings"},
    {SessionArgsError::ReceiverDamaged, MessageId::ReceiverDamaged, "receiver-damaged"},
    {SessionArgsError::ReceiverOptionDecode, MessageId::ReceiverOptionDecode, "receiver-option"},
    {SessionArgsError::ReceiverOptionExtras, MessageId::ReceiverOptionExtras, "receiver-option"},
    {SessionArgsError::ReceiverOptionAppExtras, MessageId::ReceiverOptionAppExtras, "receiver-option"},
    {SessionArgsError::ReceiverArgsDecode, MessageId::ReceiverArgsDecode, "receiver-args"},
    {SessionArgsError::ReceiverArgsExtras, MessageId::ReceiverArgsExtras, "receiver-args"},
    {SessionArgsError::ReceiverArgsAppExtras, MessageId::ReceiverArgsAppExtras, "receiver-args"},
    {SessionArgsError::AirspyFrequency, MessageId::AirspyFrequency, "airspy-frequency"},
    {SessionArgsError::ProfileProtocol, MessageId::ProfileProtocol, "encryption"},
    {SessionArgsError::ExtraStructure, MessageId::ExtraStructure, "extra-structure"},
    {SessionArgsError::ProfileArguments, MessageId::ProfileArguments, "encryption"},
    {SessionArgsError::IqCaptureOption, MessageId::IqCaptureOption, "iq-capture-option"},
    {SessionArgsError::IqCaptureFile, MessageId::IqCaptureFile, "iq-capture-file"},
    {SessionArgsError::IqCaptureRequest, MessageId::IqCaptureRequest, "iq-capture-request"},
    {SessionArgsError::HostOption, MessageId::HostOption, "host-option"},
    {SessionArgsError::SettingsUnread, MessageId::LibraryStartUnreadable, "settings-unread"},
};

constexpr std::size_t kMessageCount = sizeof(kMessages) / sizeof(kMessages[0]);
constexpr std::size_t kErrorCount = sizeof(kErrors) / sizeof(kErrors[0]);

constexpr bool
messages_in_enum_order() {
    for (std::size_t i = 0; i < kMessageCount; ++i) {
        if (static_cast<std::size_t>(kMessages[i].id) != i) {
            return false;
        }
    }
    return true;
}

constexpr bool
errors_in_enum_order() {
    for (std::size_t i = 0; i < kErrorCount; ++i) {
        if (static_cast<std::size_t>(kErrors[i].error) != i) {
            return false;
        }
    }
    return true;
}

static_assert(kMessageCount == static_cast<std::size_t>(MessageIdLast) + 1U, "every MessageId value needs a row");
static_assert(messages_in_enum_order(), "the rows of kMessages must follow the MessageId order");
static_assert(kErrorCount == static_cast<std::size_t>(SessionArgsErrorLast) + 1U,
              "every SessionArgsError value needs a row");
static_assert(errors_in_enum_order(), "the rows of kErrors must follow the SessionArgsError order");

} // namespace

const char*
message_source(MessageId id) {
    const auto row = static_cast<std::size_t>(id);
    return row < kMessageCount ? kMessages[row].source : "";
}

Text
message_text(const char* source, const std::vector<Text>& args) {
    const Text text = from_c_text(source);
    Text out;
    std::size_t at = 0;
    while (at < text.size()) {
        /* "%1" is args[0]. A place is one or two digits; a '%' before anything else is a '%'. */
        std::size_t place = 0;
        std::size_t end = at + 1;
        while (text[at] == u'%' && end < text.size() && end < at + 3 && text[end] >= u'0' && text[end] <= u'9') {
            place = place * 10 + (text[end] - u'0');
            ++end;
        }
        if (place >= 1 && place <= args.size()) {
            out += args[place - 1];
            at = end;
        } else {
            out += text[at];
            ++at;
        }
    }
    return out;
}

Message
error_message(SessionArgsError error) {
    const auto row = static_cast<std::size_t>(error);
    Message message;
    if (row < kErrorCount) {
        message.id = kErrors[row].message;
    }
    if (message.id == MessageId::AmBandwidth) {
        message.args.push_back(am_bandwidth_choices());
    }
    return message;
}

Message
structure_message(const ArgvFault& fault, const Text& name) {
    const Text who = name.empty() ? Text(u"This source") : u'\u201c' + name + u'\u201d';
    const Text why = fault.detail.empty() ? Text() : u": " + fault.detail;
    switch (fault.field) {
        case SessionArgsField::AppExtras: return {MessageId::AppExtrasRefused, {why}};
        case SessionArgsField::SystemExtras: return {MessageId::ExtrasRefused, {who, why}};
        case SessionArgsField::DecodeFlag:
            return why.empty() ? Message{MessageId::DecodeFlagUnreadable, {who}}
                               : Message{MessageId::DecodeFlagRefused, {who, why}};
        case SessionArgsField::Item:
        case SessionArgsField::None:
        default: return {MessageId::SettingsRefused, {who, why}};
    }
}

MessageId
structure_advice(const ArgvFault& fault, bool computer) {
    if (fault.field == SessionArgsField::AppExtras) {
        return computer ? MessageId::ClickRetry : MessageId::TapRetry;
    }
    return fault.field == SessionArgsField::DecodeFlag && fault.detail.empty() ? MessageId::ChooseDecodeMode
                                                                               : MessageId::EditSource;
}

const char*
field_name(SessionArgsField field) {
    switch (field) {
        case SessionArgsField::SystemExtras: return "systemExtras";
        case SessionArgsField::AppExtras: return "appExtras";
        case SessionArgsField::DecodeFlag: return "decodeFlag";
        case SessionArgsField::Item: return "item";
        case SessionArgsField::None:
        default: return "";
    }
}

const char*
error_code(SessionArgsError error) {
    const auto row = static_cast<std::size_t>(error);
    return row < kErrorCount ? kErrors[row].code : "encryption";
}

} // namespace dsd_session
