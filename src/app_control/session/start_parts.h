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

/** @brief Every refusal that comes before the numbers, the profile and the keys. */
Refusal build_refusal(const SystemInput& system, const StartPrefs& prefs);

/* ---- start_args.cpp ---- */

/** @brief build_start() for its answer alone: the arguments are erased. */
StartArgs try_start(const SystemInput& system, const StartPrefs& prefs);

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

} // namespace dsd_session

#endif /* DSD_NEO_SRC_APP_CONTROL_SESSION_START_PARTS_H_ */
