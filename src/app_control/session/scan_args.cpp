// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* A scan's arguments are those of a start that has a receiver alone, then the scan's own, then the app's extra options.
   Those are not trimmed, as a system's are: a no-break space at either end is a word. */

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/core/trunk_scan_lists.h>
#include <string>
#include <utility>
#include <vector>

#include "start_parts.h"
#include "text_rules.h"

namespace dsd_session {

namespace {

using Args = std::vector<Text>;

/* ---- Why a scan cannot start ---- */

/* Whether @p text is a whole number from -1 to @p max. */
bool
tuner_number(const Text& text, int max) {
    int value = 0;
    return parse_int(text, &value) && value >= -1 && value <= max;
}

bool
tuner_numbers_fit(const ScanListInput& list) {
    int khz = 0;
    return tuner_number(list.gain_text, 49) && parse_int(list.bandwidth_text, &khz) && khz >= -1
           && (list.tuner.bias_tee.is_bool || tuner_number(list.bias_text, 1));
}

/* Every refusal that is a scan's own. The receiver's follow, from the start that has it alone. */
Message
scan_refusal(const ScanListInput& list, const ScanTargets& targets, const StartPrefs& prefs) {
    SessionArgsError error = scan_receiver_error(list.tuner, prefs);
    if (error == SessionArgsError::None) {
        error = scan_extras_error(prefs);
    }
    if (error != SessionArgsError::None) {
        return error_message(error);
    }
    if (targets.csv_paths.empty() || targets.csv_paths.size() > DSD_TRUNK_SCAN_MAX_LISTS) {
        return {MessageId::ScanListCount, {number(DSD_TRUNK_SCAN_MAX_LISTS)}};
    }
    if (list.tuner.source_is_text && list.tuner.source == u"rtltcp"
        && endpoint_error(list.tuner.host, list.tuner.port) != MessageId::None) {
        return {MessageId::ScanEndpoint, {}};
    }
    if (!tuner_numbers_fit(list)) {
        return {MessageId::ScanTuner, {}};
    }
    return {scan_rate_error(list.tuner, targets.tetra, prefs.bandwidth_khz), {}};
}

/* ---- The arguments ---- */

/* A start on the receiver of @p tuner and nothing else of a list. What a scan writes itself, the app's switches and its
   extra options, is left out. */
TypedStart
receiver_start(const TunerInput& tuner, const ScanTargets& targets, const StartPrefs& prefs) {
    TypedStart start;
    start.system.tuner = tuner;
    start.system.tuner.freq_mhz = targets.first_freq_mhz;
    if (targets.tetra) {
        const OptionalInt own = tuner.bandwidth_khz;
        start.system.tuner.bandwidth_khz = {
            true, requested_bandwidth_khz(u"-fT", own.valid ? own.value : -1, prefs.bandwidth_khz)};
    }
    start.prefs = prefs;
    start.prefs.skip_encrypted = false;
    start.prefs.auto_ppm = false;
    start.prefs.relaxed_crc = false;
    start.prefs.extra_args.clear();
    return start;
}

void
append_scan_options(Args* args, const ScanListInput& list, const Args& csv_paths, const StartPrefs& prefs,
                    ArgRuns* runs) {
    for (const Text& path : csv_paths) {
        append(args, {u"--trunk-scan", path_value(path)});
    }
    append_file(args, u"-G", list.group_csv);
    append_file(args, u"--src-csv", list.source_csv);
    if (list.dwell_ms.valid && list.dwell_ms.value != 0) {
        append(args, {u"--trunk-scan-dwell-ms", list.dwell_text});
    }
    if (list.hold_ms.valid && list.hold_ms.value != 0) {
        append(args, {u"--trunk-scan-activity-hold-ms", list.hold_text});
    }
    /* Off is said too: a settings file that the extra options name can turn either on. */
    append(args, {list.voice_only ? u"--scan-voice-only" : u"--no-scan-voice-only",
                  list.skip_silent ? u"--scan-skip-silent" : u"--no-scan-skip-silent"});
    if (prefs.skip_encrypted) {
        append(args, {u"--enc-lockout"});
    }
    if (prefs.auto_ppm && list.tuner.source != u"airspy") {
        append(args, {u"--auto-ppm"});
    }
    const Args extras = words(prefs.extra_args);
    if (prefs.relaxed_crc && !sets_crc(extras)) {
        append(args, {u"-F"});
    }
    append_run(args, extras, &runs->app);
}

/* ---- Lists that one session scans ---- */

/* A setting as a session on the list runs it, and the sentence for one that differs. One that the list's receiver does
   not have is empty and equal to any such. */
struct ScanSetting {
    MessageId conflict = MessageId::None;
    Args value;
};

/* The effective Airspy settings but the serial, which names the receiver. */
Args
airspy_settings(const TunerInput& tuner) {
    Args values;
    if (tuner.source == u"airspy") {
        const AirspyInput defaults = airspy_defaults();
        for (std::size_t i = 1; i < kAirspyKeyCount; ++i) {
            values.push_back(airspy_setting(tuner.airspy, defaults, i));
        }
    }
    return values;
}

/* The PPM correction as a number, or as it is written when it is none. */
Text
ppm_setting(const TunerInput& tuner, const StartPrefs& prefs) {
    const Text ppm = ppm_text(tuner, prefs);
    int value = 0;
    return parse_int(ppm, &value) ? number(value) : ppm;
}

Text
milliseconds(const OptionalInt& own, int engine_default) {
    return number(own.valid && own.value > 0 ? own.value : engine_default);
}

/* In the order a conflict is looked for. */
std::vector<ScanSetting>
scan_settings(const ScanListInput& list, bool tetra, const StartPrefs& prefs) {
    const TunerInput& tuner = list.tuner;
    const bool rtl = tuner.source == u"usb" || tuner.source == u"rtltcp";
    const int gain = tuner.gain_db.valid && tuner.gain_db.value >= 0 ? tuner.gain_db.value : prefs.gain_db;
    const bool bias = rtl && bias_tee_on(tuner.bias_tee, prefs.bias_tee);
    return {
        {MessageId::DifferentReceiver, {receiver_identity(tuner, list.file_path)}},
        {MessageId::DifferentGain, rtl ? Args{number(gain)} : Args{}},
        {MessageId::DifferentPpm, rtl ? Args{ppm_setting(tuner, prefs)} : Args{}},
        {MessageId::DifferentBandwidth,
         is_radio(tuner.source) ? Args{number(scan_bandwidth_khz(tuner, tetra, prefs.bandwidth_khz))} : Args{}},
        {MessageId::DifferentBiasTee, {number(bias ? 1 : 0)}},
        {MessageId::DifferentAirspy, airspy_settings(tuner)},
        {MessageId::DifferentVoiceOnly, {number(list.voice_only ? 1 : 0)}},
        {MessageId::DifferentSkipSilent, {number(list.skip_silent ? 1 : 0)}},
        {MessageId::DifferentDwell, {milliseconds(list.dwell_ms, kDefaultScanDwellMs)}},
        {MessageId::DifferentHold, {milliseconds(list.hold_ms, kDefaultScanHoldMs)}},
        {MessageId::DifferentTalkgroups, {list.group_csv}},
        {MessageId::DifferentAliases, {list.source_csv}},
    };
}

} // namespace

ScanArgs
build_scan(const ScanListInput& list, const ScanTargets& targets, const StartPrefs& prefs) {
    ScanListInput run = list;
    StartPrefs app = prefs;
    app.extra_args = scan_extras(prefs.extra_args);
    (void)apply_app_receiver(&run, app.app_receiver);
    ScanArgs built;
    built.refusal = scan_refusal(run, targets, app);
    if (built.refusal.id != MessageId::None) {
        return built;
    }
    ArgRuns runs;
    Args app_receiver;
    StartArgs start = unchecked_start(receiver_start(run.tuner, targets, app), &app_receiver, &runs);
    if (start.refusal.error != SessionArgsError::None) {
        /* The refusal's own sentence: a closer one would name a system. */
        built.refusal = error_message(start.refusal.error);
        return built;
    }
    built.args = std::move(start.args);
    append_scan_options(&built.args, run, targets.csv_paths, app, &runs);
    append(&built.args, app_receiver);
    if (app.check_structure
        && argv_error(built.args, Text(), runs, app.config_path, &built.fault) != SessionArgsError::None) {
        erase_args(&built.args);
        built.refusal = structure_message(built.fault, Text());
    }
    return built;
}

SessionArgsError
scan_receiver_error(TunerInput tuner, const StartPrefs& prefs) {
    if (prefs.settings_unread) {
        return SessionArgsError::SettingsUnread;
    }
    const AppReceiver& receiver = prefs.app_receiver;
    (void)apply_app_receiver(&tuner, receiver);
    if (tuner.app_receiver) {
        return receiver_words_error(words(typed_text(prefs.extra_args)), SessionArgsError::ReceiverOptionAppExtras,
                                    SessionArgsError::ReceiverArgsAppExtras);
    }
    return receiver.damaged && app_receiver_applies(tuner.source, receiver) ? SessionArgsError::ReceiverDamaged
                                                                            : SessionArgsError::None;
}

SessionArgsError
scan_extras_error(const StartPrefs& prefs) {
    const Text options = scan_extras(prefs.extra_args);
    if (!scan_extra_safe(options)) {
        return SessionArgsError::UnsafeOption;
    }
    return extra_incomplete(options) ? SessionArgsError::ExtraIncomplete : app_owned_error(options, prefs);
}

int
scan_bandwidth_khz(const TunerInput& tuner, bool tetra, int app_khz) {
    return effective_bandwidth_khz(tetra ? u"-fT" : u"", tuner.source,
                                   tuner.bandwidth_khz.valid ? tuner.bandwidth_khz.value : -1, app_khz);
}

MessageId
scan_rate_error(const TunerInput& tuner, bool tetra, int app_khz) {
    return tetra && !tetra_runs_on(tuner.source, scan_bandwidth_khz(tuner, true, app_khz)) ? MessageId::ScanTetraRate
                                                                                           : MessageId::None;
}

MessageId
scan_join_conflict(const ScanListInput& primary, const ScanListInput& other, bool tetra, const StartPrefs& prefs) {
    const std::vector<ScanSetting> mine = scan_settings(primary, tetra, prefs);
    const std::vector<ScanSetting> theirs = scan_settings(other, tetra, prefs);
    const auto differing =
        std::mismatch(mine.begin(), mine.end(), theirs.begin(),
                      [](const ScanSetting& one, const ScanSetting& two) { return one.value == two.value; });
    return differing.first == mine.end() ? MessageId::None : differing.first->conflict;
}

bool
scan_hold_id_valid(const Text& id) {
    const bool control =
        std::any_of(id.begin(), id.end(), [](char16_t unit) { return unit < 0x20 || (unit >= 0x7F && unit <= 0x9F); });
    const std::size_t bytes = c_text(id).size();
    return !control && bytes > 0 && bytes < sizeof(dsd_opts::trunk_scan_hold_id);
}

std::vector<Text>
with_scan_hold(std::vector<Text> args, const Text& id) {
    /* After the last list, before the extra options: a "--" among those would make it a stray word. */
    const auto last = std::find(args.rbegin(), args.rend(), u"--trunk-scan");
    if (!scan_hold_id_valid(id) || last == args.rend() || last == args.rbegin()) {
        erase_args(&args);
        return args;
    }
    const Args hold{u"--trunk-scan-hold", id};
    args.insert(last.base() + 1, hold.begin(), hold.end());
    return args;
}

} // namespace dsd_session
