// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the steps of a start share: its fields as the arguments carry them, the refusals, the built arguments and
 * their check.
 */
#ifndef DSD_NEO_SRC_APP_CONTROL_SESSION_START_PARTS_H_
#define DSD_NEO_SRC_APP_CONTROL_SESSION_START_PARTS_H_

#include <cstddef>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <string>
#include <vector>

namespace dsd_session {

/* ---- extra_gates.cpp ---- */

/** @brief Whether one of @p given is one of the options @p names, alone or as "name=value". */
bool any_named(const std::vector<Text>& given, std::initializer_list<const char16_t*> names);

/** @brief Whether @p given chooses the input as a start reads it, where an -i needs its value. A value that is U+FEFF
 * alone reads as none, as it always has. */
bool chooses_input(const std::vector<Text>& given);

/** @brief Whether the last -f in @p decode_flag selects @p mode, by its value's first letter as the decoder reads it. */
bool selects_mode(const Text& decode_flag, char16_t mode);

/** @brief Why the words @p given of one typed field would keep an app receiver, whose options come after them, from being
 * the one opened: @p input when they choose an input of another sort, @p hides when they keep later options from being
 * read; else None. */
SessionArgsError receiver_words_error(const std::vector<Text>& given, SessionArgsError input, SessionArgsError hides);

/** @brief IqCaptureOption, a CallRecording* refusal, WindowOption or HostOption when @p options take what the app
 * decides; else None. */
SessionArgsError app_owned_error(const Text& options, const StartPrefs& prefs);

/** @brief The DSP bandwidth in kHz an input spec asks for, which the radio may round: effective_bandwidth_khz(). */
int requested_bandwidth_khz(const Text& decode_flag, int system_khz, int app_khz);

/** A start whose typed fields hold the words its arguments get of them, one space between two. Every rule below reads
    this, so that none sees a word the decoder does not. */
struct TypedStart {
    SystemInput system;
    StartPrefs prefs;
};

TypedStart typed_start(const SystemInput& system, const StartPrefs& prefs);

/* ---- start_checks.cpp, for a typed start on the receiver it opens ---- */

/** @brief Whether @p source is a radio: an RTL-SDR, an Airspy or an rtl_tcp server. */
bool is_radio(const Text& source);

/** @brief The files that an -i among the typed options of a start opens as the input, as that start reads them: the
 * decode flag, @p system's extra options and the app's are one line to it. */
std::vector<Text> typed_input_files(const SystemInput& system, const StartPrefs& prefs);

/** @brief Every refusal that comes before the numbers, the profile and the keys. */
Refusal build_refusal(const SystemInput& system, const StartPrefs& prefs);

/* ---- argv_structure.cpp ---- */

/** Where in the arguments the words of one field, or what a decryption profile gave, stand. */
struct ArgRun {
    std::size_t begin = 0;
    std::size_t end = 0;
};

struct ArgRuns {
    ArgRun system;
    ArgRun app;
    ArgRun decode_flag;
    /** The profile's key files and switches, then its vendor options and its reference. A direct key stands between. */
    ArgRun profile_files;
    ArgRun profile;
};

/** @brief ExtraStructure, with the field and the reason in @p fault, when the decoder would refuse @p args;
 * ProfileArguments when the argument at fault came from the decryption profile; else None. @p decode_flag: the start's,
 * which can hide what follows it. */
SessionArgsError argv_error(const std::vector<Text>& args, const Text& decode_flag, const ArgRuns& runs,
                            const std::string& config_path, ArgvFault* fault);

/* ---- start_args.cpp ---- */

void append(std::vector<Text>* args, const std::vector<Text>& more);

/** @brief append(), with the place of @p more in @p run. */
void append_run(std::vector<Text>* args, const std::vector<Text>& more, ArgRun* run);

/** @brief A stored path as an option's value: "./" names the same file as one that begins like an option. */
Text path_value(const Text& path);

/** @brief Appends @p option with the file @p path, when there is one. A path is one argument, whatever spaces it has. */
void append_file(std::vector<Text>* args, const char16_t* option, const Text& path);

/** @brief Setting @p i of kAirspyKeys as the engine reads it: @p airspy's own, else that of @p defaults
 * (airspy_defaults()). A serial is as it was written. */
Text airspy_setting(const AirspyInput& airspy, const AirspyInput& defaults, std::size_t i);

/** @brief The PPM correction as the input spec has it: the tuner's own, else the app's. A '+' is dropped. */
Text ppm_text(const TunerInput& tuner, const StartPrefs& prefs);

/** @brief Whether the bias tee is on. An older store's yes means on, and its no follows the app, as it always did. */
bool bias_tee_on(const BiasTeeInput& bias, bool app);

/** @brief Whether one of the words @p given names the CRC policy. It is not asked whether the word is an option. */
bool sets_crc(const std::vector<Text>& given);

/** @brief build_start() for a typed start on the receiver it opens, without the check of the finished arguments. The
 * options of an app receiver go to @p app_receiver, for the caller to write last. */
StartArgs unchecked_start(const TypedStart& start, std::vector<Text>* app_receiver, ArgRuns* runs);

/** @brief build_start() for its answer alone: the arguments are erased. */
StartArgs try_start(const SystemInput& system, const StartPrefs& prefs);

} // namespace dsd_session

#endif /* DSD_NEO_SRC_APP_CONTROL_SESSION_START_PARTS_H_ */
