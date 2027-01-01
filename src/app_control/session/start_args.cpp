// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* The order of the arguments decides what a start does: of two options for the same thing the decoder keeps the last.
   The typed options come after the app's own, the confirmed radio settings after those, and an app receiver last. */

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/safe_api.h>
#include <iterator>
#include <string>
#include <vector>

#include "option_walk.h"
#include "start_parts.h"
#include "text_rules.h"

namespace dsd_session {

namespace {

static_assert(kDefaultMaxGapMs == DSD_ANALOG_RECORD_MAX_GAP_DEFAULT_MS, "the decoder's longest pause");
static_assert(kDefaultPrerollMs == DSD_ANALOG_RECORD_PREROLL_DEFAULT_MS, "the decoder's pre-roll");

using Args = std::vector<Text>;

/* ---- The numbers of a start ---- */

bool
ppm_valid(const Text& ppm) {
    const Text digits = ppm.substr(!ppm.empty() && ppm[0] == u'-' ? 1 : 0);
    return !digits.empty() && digits.find_first_not_of(u"0123456789") == Text::npos;
}

bool
read_hangtime(const SystemInput& system, const StartPrefs& prefs, double* seconds) {
    *seconds = prefs.hangtime_sec;
    const Text own = trim(system.hangtime);
    return (own.empty() || parse_real(own, seconds)) && *seconds >= 0.0 && *seconds <= 30.0;
}

SessionArgsError
value_error(const SystemInput& system, const StartPrefs& prefs, double* hangtime) {
    if (is_radio(system.tuner.source) && !ppm_valid(ppm_text(system.tuner, prefs))) {
        return SessionArgsError::Ppm;
    }
    if (!read_hangtime(system, prefs, hangtime)) {
        return SessionArgsError::Hangtime;
    }
    return profile_compatible(system) ? key_fields_error(system) : SessionArgsError::ProfileProtocol;
}

/* ---- The receiver ---- */

/* The options of an Airspy's own settings. After an app receiver every one is written, so that no typed option and no
   settings file has a say, and an empty value is attached: as an argument of its own it is easily lost. */
void
append_airspy_settings(Args* args, const TunerInput& tuner) {
    const AirspyInput defaults = airspy_defaults();
    for (std::size_t i = 0; i < kAirspyKeyCount; ++i) {
        const Text key = from_c_text(kAirspyKeys[i]);
        const OptionalText& own = tuner.airspy.settings[i];
        if (!own.present && !tuner.app_receiver) {
            continue;
        }
        const Text value = tuner.app_receiver ? airspy_setting(tuner.airspy, defaults, i) : own.text;
        Text option = u"--airspy-" + key;
        std::replace(option.begin(), option.end(), u'_', u'-');
        if (value.empty() && tuner.app_receiver) {
            append(args, {option + u'='});
        } else {
            append(args, {option, value});
        }
    }
}

/* -i and what belongs to it. UDP audio is received on @p udp_address. */
Args
receiver_args(const SystemInput& system, const StartPrefs& prefs, const Text& udp_address) {
    const TunerInput& tuner = system.tuner;
    const int khz = requested_bandwidth_khz(
        system.decode_flag.text, tuner.bandwidth_khz.valid ? tuner.bandwidth_khz.value : -1, prefs.bandwidth_khz);
    const Text frequency = u':' + trim(tuner.freq_mhz) + u"M:";
    const Text endpoint = trim(tuner.host) + u':' + number(tuner.port.number);
    if (tuner.source == u"airspy") {
        Args args{u"-i", u"airspy" + frequency + number(dsp_bandwidth_khz(tuner.source, khz)) + u":0:2"};
        append_airspy_settings(&args, tuner);
        return args;
    }
    if (tuner.source == u"usb" || tuner.source == u"rtltcp") {
        const int gain = tuner.gain_db.valid && tuner.gain_db.value >= 0 ? tuner.gain_db.value : prefs.gain_db;
        /* "serial=", so that one such as "1090" is no index. */
        const Text device = tuner.source == u"rtltcp"  ? u"rtltcp:" + endpoint
                            : tuner.rtl_serial.empty() ? Text(u"rtl:0")
                                                       : u"rtl:serial=" + tuner.rtl_serial;
        return {u"-i", device + frequency + number(gain) + u':' + ppm_text(system.tuner, prefs) + u':' + number(khz)
                           + u":0:2" + (bias_tee_on(tuner.bias_tee, prefs.bias_tee) ? u":bias" : u"")};
    }
    if (tuner.source == u"udp") {
        return {u"-i", u"udp:" + udp_address + u':' + number(tuner.port.number)};
    }
    if (tuner.source == u"tcp") {
        return {u"-i", u"tcp:" + endpoint};
    }
    /* Without a file the typed options choose the input. */
    Args args;
    append_file(&args, u"-i", system.file_path);
    return args;
}

/* The first arguments, and with them everything the program around the decoder decides: that the decoder has no front end
   of its own, where the sound goes, unless it says both itself, and on which address UDP audio is received. An app receiver's options are handed
   back instead, for the end. */
Args
append_host_args(Args* args, const SystemInput& system, const StartPrefs& prefs) {
    const Text udp_address = u"0.0.0.0";
    Args receiver = receiver_args(system, prefs, udp_address);
    if (!prefs.host_options_apart) {
        append(args, {u"--frontend", u"none"});
    }
    if (!system.tuner.app_receiver) {
        append(args, receiver);
        receiver.clear();
    }
    /* For every source, since a typed -i can make it a radio. The decoder has no word for off. */
    if (prefs.squelch_default != u"off") {
        append(args, {u"--squelch-analog-default",
                      squelch_default_valid(prefs.squelch_default) ? prefs.squelch_default : kDefaultSquelch});
    }
    if (!prefs.host_options_apart) {
        append(args, {u"-o", u"pulse"});
    }
    return receiver;
}

/* ---- Files and keys ---- */

Args
profile_file_args(const ProfileInput& profile) {
    Args args;
    append_file(&args, u"-K", profile.keys_hex_csv);
    append_file(&args, u"-k", profile.keys_dec_csv);
    append_file(&args, u"--dmr-tg-key-csv", profile.dmr_tg_key_csv);
    if (profile.dmr_tg_key_clear) {
        append(&args, {u"--dmr-tg-key-clear"});
    }
    if (profile.clear_keys) {
        append(&args, {u"--no-decryption-keys"});
    }
    if (profile.force.valid && profile.force.value == 0) {
        append(&args, {u"--no-force-key"});
    } else if (profile.force.valid && profile.force.value == 1) {
        append(&args, {u"-4"});
    } else if (profile.force.valid && profile.force.value > 1) {
        append(&args, {u"--dmr-force-algid", hex_number(profile.force.value)});
    }
    return args;
}

/* Keys go straight into the arguments, which are erased when they are dropped. */
void
append_vendor_args(Args* args, const ProfileInput& profile, ArgRun* run) {
    run->begin = args->size();
    bool path = false;
    for (const Text& given : profile.vendor_args) {
        args->push_back(path ? path_value(given) : given);
        path = given == u"--dmr-vertex-ks-csv";
    }
    if (!profile.reference.empty()) {
        append(args, {u"--key-profile-ref", profile.reference});
    }
    run->end = args->size();
}

void
append_key(Args* args, const SystemInput& system) {
    static const struct {
        const char16_t* type;
        const char16_t* option;
    } kTypes[] = {{u"basic", u"-b"},
                  {u"hex", u"-H"},
                  {u"rc4", u"-1"},
                  {u"scrambler", u"-R"},
                  {u"m17Scrambler", u"--m17-scrambler-key"},
                  {u"m17Aes", u"--m17-aes-key"}};

    const auto* const row = std::find_if(std::begin(kTypes), std::end(kTypes),
                                         [&system](const auto& known) { return system.key_type == known.type; });
    if (row != std::end(kTypes)) {
        args->push_back(row->option);
        args->push_back(key_value_normalize(system.key_type, system.key_value));
    }
    if (system.force_key.value != 0) {
        append(args, {system.force_key.value == 1 ? u"-4" : u"-0"});
    }
}

void
append_files_and_keys(Args* args, const SystemInput& system, ArgRuns* runs) {
    append_file(args, u"-C", system.channel_csv);
    append_file(args, u"-G", system.group_csv);
    append_file(args, system.key_csv_hex ? u"-K" : u"-k", system.key_csv);
    append_file(args, u"--p25-bandplan", system.bandplan_csv);
    append_file(args, u"--src-csv", system.source_csv);
    append_run(args, profile_file_args(system.profile), &runs->profile_files);
    append_key(args, system);
    append_vendor_args(args, system.profile, &runs->profile);
}

/* ---- Recording and options ---- */

/* The folder and its journal are named even when no call is recorded, so that a typed -P records there too. The rest
   goes with the app's own -P. */
void
append_recording(Args* args, const StartPrefs& prefs) {
    if (!prefs.recording_folder.empty()) {
        append_file(args, u"-7", prefs.recording_folder);
        append_file(args, u"--wav-journal", prefs.recording_folder + u"/recordings.jsonl");
        if (prefs.record_calls) {
            append(args, {u"-P"});
            if (prefs.record_unknown_only) {
                append(args, {u"--record-unknown-only"});
            }
            append(args, {u"--analog-record-max-gap-ms", number(prefs.analog_max_gap_ms), u"--analog-record-preroll-ms",
                          number(prefs.analog_preroll_ms)});
        }
    }
    if (!prefs.iq_capture_path.empty()) {
        append_file(args, u"--iq-capture", prefs.iq_capture_path);
        append(args, {u"--iq-capture-format", u"auto", u"--iq-capture-max-mb", number(prefs.iq_capture_max_mb)});
    }
}

void
append_options(Args* args, const SystemInput& system, const StartPrefs& prefs, double hangtime, ArgRuns* runs) {
    append_run(args, words(system.decode_flag.text), &runs->decode_flag);
    if (system.trunking) {
        append(args, {u"-T"});
    }
    append(args, {prefs.persist_lockouts ? u"--tg-lockout-persist" : u"--tg-lockout-session"});
    if (prefs.skip_encrypted) {
        append(args, {u"--enc-lockout"});
    }
    if (prefs.auto_ppm && system.tuner.source != u"airspy") {
        append(args, {u"--auto-ppm"});
    }
    append(args, {u"-t", tenths(hangtime)});
    const Args own = words(system.extra_args);
    const Args app = words(prefs.extra_args);
    if (prefs.relaxed_crc && !sets_crc(own) && !sets_crc(app)) {
        append(args, {u"-F"});
    }
    append_recording(args, prefs);
    append_run(args, own, &runs->system);
    append_run(args, app, &runs->app);
    append(args, radio_settings_args(system.radio));
}

/* @p run after @p count arguments went in at @p at. */
void
shift(ArgRun* run, std::size_t at, std::size_t count) {
    if (run->begin >= at) {
        run->begin += count;
        run->end += count;
    } else if (run->end > at) {
        run->end += count;
    }
}

/* The file of the saved DMR channels comes after a typed one, and before a "--" that would hide it. */
void
insert_dmr_channels(Args* args, const Text& path, ArgRuns* runs) {
    if (path.empty()) {
        return;
    }
    Args option;
    append_file(&option, u"--dmr-chan-overrides", path);
    const std::size_t at = long_options_end(*args);
    args->insert(args->begin() + static_cast<std::ptrdiff_t>(at), option.begin(), option.end());
    for (ArgRun* run : {&runs->system, &runs->app, &runs->decode_flag, &runs->profile_files, &runs->profile}) {
        shift(run, at, option.size());
    }
}

} // namespace

void
append(Args* args, const Args& more) {
    args->insert(args->end(), more.begin(), more.end());
}

void
append_run(Args* args, const Args& more, ArgRun* run) {
    run->begin = args->size();
    append(args, more);
    run->end = args->size();
}

void
erase_args(std::vector<Text>* args) {
    for (Text& arg : *args) {
        if (!arg.empty()) {
            DSD_SECURE_ZERO(&arg[0], arg.size() * sizeof(char16_t));
        }
    }
    args->clear();
}

Text
path_value(const Text& path) {
    return !path.empty() && path[0] == u'-' ? u"./" + path : path;
}

void
append_file(Args* args, const char16_t* option, const Text& path) {
    if (!path.empty()) {
        append(args, {option, path_value(path)});
    }
}

Text
airspy_setting(const AirspyInput& airspy, const AirspyInput& defaults, std::size_t i) {
    const OptionalText& own = airspy.settings[i];
    if (!own.present) {
        return defaults.settings[i].text;
    }
    const Text key = from_c_text(kAirspyKeys[i]);
    if (key == u"serial") {
        return own.text;
    }
    return key == u"gain_mode" && !airspy.gain_mode.empty() ? airspy.gain_mode : airspy_value(key, own.text);
}

Text
ppm_text(const TunerInput& tuner, const StartPrefs& prefs) {
    const Text ppm = trim(tuner.ppm);
    if (ppm.empty()) {
        return number(prefs.ppm);
    }
    return ppm[0] == u'+' ? ppm.substr(1) : ppm;
}

bool
bias_tee_on(const BiasTeeInput& bias, bool app) {
    if (bias.is_bool) {
        return bias.on || app;
    }
    return bias.number.valid && (bias.number.value == 0 || bias.number.value == 1) ? bias.number.value == 1 : app;
}

bool
sets_crc(const Args& given) {
    return std::any_of(given.begin(), given.end(),
                       [](const Text& word) { return word == u"-F" || word == u"--strict-crc"; });
}

StartArgs
unchecked_start(const TypedStart& start, Args* app_receiver, ArgRuns* runs) {
    double hangtime = 0.0;
    StartArgs built;
    built.refusal = build_refusal(start.system, start.prefs);
    if (built.refusal.error == SessionArgsError::None) {
        built.refusal.error = value_error(start.system, start.prefs, &hangtime);
    }
    if (built.refusal.error == SessionArgsError::None) {
        *app_receiver = append_host_args(&built.args, start.system, start.prefs);
        append_files_and_keys(&built.args, start.system, runs);
        append_options(&built.args, start.system, start.prefs, hangtime, runs);
        insert_dmr_channels(&built.args, start.system.dmr_overrides_path, runs);
    }
    return built;
}

StartArgs
build_start(const SystemInput& system, const StartPrefs& prefs) {
    TypedStart start = typed_start(system, prefs);
    (void)apply_app_receiver(&start.system.tuner, prefs.app_receiver);
    ArgRuns runs;
    Args app_receiver;
    StartArgs built = unchecked_start(start, &app_receiver, &runs);
    append(&built.args, app_receiver);
    if (built.refusal.error == SessionArgsError::None && prefs.check_structure) {
        built.refusal.error =
            argv_error(built.args, start.system.decode_flag.text, runs, prefs.config_path, &built.fault);
        if (built.refusal.error != SessionArgsError::None) {
            erase_args(&built.args);
        }
    }
    return built;
}

StartArgs
try_start(const SystemInput& system, const StartPrefs& prefs) {
    StartArgs built = build_start(system, prefs);
    erase_args(&built.args);
    return built;
}

Message
saved_row_error(SystemInput system, StartPrefs prefs) {
    system.tuner.app_receiver = false;
    prefs.app_receiver = AppReceiver();
    prefs.check_structure = false;
    return refusal_message(try_start(system, prefs).refusal);
}

std::string
dmr_channels_csv(const std::vector<DmrChannel>& channels) {
    std::string csv = channels.empty() ? "" : "lpcn,frequency_hz\n";
    for (const DmrChannel& channel : channels) {
        csv += std::to_string(channel.lpcn) + ',' + std::to_string(channel.hz) + '\n';
    }
    return csv;
}

} // namespace dsd_session
