// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* Which refusal a start gets when several fit is part of its behaviour: keep the order of the checks. */

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/runtime/input_spec.h>
#include <string>
#include <vector>

#include "option_walk.h"
#include "start_parts.h"
#include "text_rules.h"

namespace dsd_session {

namespace {

/* The typed fields as the arguments carry them: the decode flag, the system's extra options, the app's. */
OptionReading
typed_options(const SystemInput& system, const StartPrefs& prefs) {
    return read_options(words(system.decode_flag.text + u' ' + system.extra_args + u' ' + prefs.extra_args));
}

/* ---- Inputs a saved system cannot start ---- */

/* @p input as -i takes it: the name of a known input in lower case. */
std::string
input_spec(const Text& input) {
    std::string spec = c_text(input);
    dsd_input_spec_normalize_scheme(&spec[0]);
    return spec;
}

/* The refusal of an input that names an I/Q stream or IF audio, each with its sentence; None for any other input. */
Refusal
stream_refusal(const Text& input, MessageId iq_stream, MessageId if_audio) {
    const std::string spec = input_spec(input);
    const dsd_fixed_stream_kind kind = dsd_opts_audio_in_dev_fixed_stream_kind(spec.c_str());
    if (kind == DSD_FIXED_STREAM_NONE) {
        return {};
    }
    return {SessionArgsError::FixedStreamInput, {kind == DSD_FIXED_STREAM_IF_AUDIO ? if_audio : iq_stream, {}}};
}

/* The first -i in @p options that names a stream. */
Refusal
stream_option_refusal(const Text& options) {
    const OptionReading reading = read_options(words(options));
    for (const Text& input : reading.inputs) {
        const Refusal refusal = stream_refusal(input, MessageId::IqStreamOption, MessageId::IfAudioOption);
        if (refusal.error != SessionArgsError::None) {
            return refusal;
        }
    }
    return {};
}

/* A recording whose path the decoder would open as a stream. */
Refusal
stream_file_refusal(const SystemInput& system) {
    return system.tuner.source == u"file"
               ? stream_refusal(system.file_path, MessageId::IqStreamFile, MessageId::IfAudioFile)
               : Refusal{};
}

/* The last -i in @p reading, empty for none. */
Text
last_input(const OptionReading& reading) {
    return reading.inputs.empty() ? Text() : from_c_text(input_spec(reading.inputs.back()));
}

/* Whether the input @p spec is a file: a serial that reads like a file's name is none. */
bool
names_file(const Text& spec) {
    const std::string dev = c_text(spec);
    return !spec.empty() && dsd_opts_audio_in_dev_is_radio_spec(dev.c_str()) == 0
           && dsd_opts_audio_in_dev_is_pulse_spec(dev.c_str()) == 0
           && dsd_opts_audio_in_dev_is_tcp_spec(dev.c_str()) == 0 && dsd_opts_audio_in_dev_is_udp_spec(dev.c_str()) == 0
           && dsd_opts_audio_in_dev_is_m17udp_spec(dev.c_str()) == 0;
}

/* An I/Q capture that -i would play as audio: the recording, or the last typed -i, which the app receiver comes after.
   Typed, it has a sentence that names the field, and the app's options come last. */
Refusal
capture_refusal(const SystemInput& system, const StartPrefs& prefs) {
    const OptionReading typed = typed_options(system, prefs);
    if (any_named(typed.names, {u"--iq-replay"})) {
        return {};
    }
    const Text input = last_input(typed);
    if (!system.tuner.app_receiver && names_file(input) && iq_capture_name(input)) {
        const bool app = !last_input(read_options(words(prefs.extra_args))).empty();
        return {SessionArgsError::IqCaptureFile,
                {app ? MessageId::IqCaptureInAppExtras : MessageId::IqCaptureInExtras, {}}};
    }
    return {system.tuner.source == u"file" && iq_capture_name(system.file_path) ? SessionArgsError::IqCaptureFile
                                                                                : SessionArgsError::None,
            {}};
}

/* ---- The receiver, and what it can decode ---- */

SessionArgsError
app_receiver_error(const SystemInput& system, const StartPrefs& prefs) {
    if (system.tuner.app_receiver) {
        return app_receiver_options_error(system, prefs.extra_args);
    }
    return prefs.app_receiver.damaged && app_receiver_applies(system.tuner.source, prefs.app_receiver)
               ? SessionArgsError::ReceiverDamaged
               : SessionArgsError::None;
}

/* An Airspy's settings are passed whatever opens the input, its serial only when the start does. */
SessionArgsError
airspy_field_error(AirspyInput airspy, bool typed_input) {
    if (typed_input) {
        airspy.settings[0] = OptionalText();
    }
    switch (airspy_error(airspy)) {
        case MessageId::None: return SessionArgsError::None;
        case MessageId::AirspySerial: return SessionArgsError::AirspySerial;
        default: return SessionArgsError::AirspySettings;
    }
}

/* Why the fields of the receiver cannot open it. With @p typed_input the typed options choose the input, and what it
   needs is the decoder's to judge. */
SessionArgsError
receiver_field_error(const TunerInput& tuner, bool typed_input) {
    const Text& source = tuner.source;
    if (source == u"airspy") {
        return airspy_field_error(tuner.airspy, typed_input);
    }
    const bool network = source == u"rtltcp" || source == u"tcp";
    if (!network && source != u"usb" && source != u"udp" && source != u"file") {
        return SessionArgsError::Source;
    }
    if (typed_input) {
        return SessionArgsError::None;
    }
    if ((network && endpoint_error(tuner.host, tuner.port) != MessageId::None)
        || (source == u"udp" && !tuner.port.valid)) {
        return SessionArgsError::Endpoint;
    }
    return source == u"usb" && !tuner.rtl_serial.empty() && !rtl_serial_valid(tuner.rtl_serial)
               ? SessionArgsError::RtlSerial
               : SessionArgsError::None;
}

/* What a file or network audio cannot decode: it arrives demodulated, except from a symbol capture. A recording that is
   missing is named before what the decode mode would need of it. */
SessionArgsError
audio_error(const SystemInput& system, const Text& decode_flag) {
    if (selects_mode(decode_flag, u'M')) {
        return SessionArgsError::AmNeedsRadio;
    }
    const bool file = system.tuner.source == u"file";
    if (file && trim(system.file_path).empty()) {
        return SessionArgsError::RecordingMissing;
    }
    const bool symbols = file && dsd_opts_audio_in_dev_is_symbol_capture(c_text(system.file_path).c_str()) != 0;
    return selects_mode(decode_flag, u'T') && !symbols ? SessionArgsError::TetraNeedsIq : SessionArgsError::None;
}

/* The decode flag a start is judged by: none when the extra options choose the mode after it. Confirmed radio settings
   come later still, and theirs is the decode flag itself. */
Text
judged_decode_flag(const SystemInput& system, const StartPrefs& prefs) {
    const bool replaced = !system.radio.decode_flag.present
                          && !read_options(words(system.extra_args + u' ' + prefs.extra_args)).modes.empty();
    return replaced ? Text() : system.decode_flag.text;
}

/* What a radio cannot tune or decode. An AM width that is typed is the decoder's to judge. */
SessionArgsError
radio_error(const SystemInput& system, const StartPrefs& prefs, bool typed_input) {
    const TunerInput& tuner = system.tuner;
    if (freq_hz(tuner.freq_mhz) == 0U) {
        return SessionArgsError::Frequency;
    }
    if (typed_input) {
        return SessionArgsError::None;
    }
    const Text judged = judged_decode_flag(system, prefs);
    const int khz =
        effective_bandwidth_khz(system.decode_flag.text, tuner.source,
                                tuner.bandwidth_khz.valid ? tuner.bandwidth_khz.value : -1, prefs.bandwidth_khz);
    if (selects_mode(judged, u'M') && !am_fits_bandwidth(tuner.source, khz)
        && !any_named(typed_options(system, prefs).names, {u"--am-bandwidth-hz"})) {
        return SessionArgsError::AmBandwidth;
    }
    return selects_mode(judged, u'T') && !tetra_runs_on(tuner.source, khz) ? SessionArgsError::TetraRate
                                                                           : SessionArgsError::None;
}

/* What an Airspy cannot tune: a range of a Signal search, then the frequency the start begins on. */
Refusal
airspy_frequency_refusal(const SystemInput& system) {
    if (system.signal_search) {
        const Message range = airspy_ranges_error(system.search_ranges);
        if (range.id != MessageId::None) {
            return {SessionArgsError::AirspyFrequency, range};
        }
    }
    const Text mhz = trim(system.tuner.freq_mhz);
    if (airspy_tunes(freq_hz(mhz))) {
        return {};
    }
    const Text who = system.name.empty() ? Text(u"This system") : u'\u201c' + system.name + u'\u201d';
    return {SessionArgsError::AirspyFrequency, {MessageId::AirspyRange, {who + u" at " + mhz + u" MHz"}}};
}

Refusal
source_refusal(const SystemInput& system, const StartPrefs& prefs) {
    const Text& source = system.tuner.source;
    const bool typed_input =
        !system.tuner.app_receiver
        && chooses_input(words(system.decode_flag.text + u' ' + system.extra_args + u' ' + prefs.extra_args));
    SessionArgsError error = receiver_field_error(system.tuner, typed_input);
    if (error == SessionArgsError::None) {
        if (is_radio(source)) {
            error = radio_error(system, prefs, typed_input);
        } else if (!typed_input) {
            error = audio_error(system, judged_decode_flag(system, prefs));
        }
    }
    return error == SessionArgsError::None && !typed_input && source == u"airspy" ? airspy_frequency_refusal(system)
                                                                                  : Refusal{error, {}};
}

/* ---- The typed options ---- */

/* All typed options, those of the extra options first. */
Text
extras_then_flag(const SystemInput& system, const StartPrefs& prefs) {
    return system.extra_args + u' ' + prefs.extra_args + u' ' + system.decode_flag.text;
}

/* What the extra options, and the decode flag with them, may not hold. */
Refusal
extra_refusal(const SystemInput& system, const StartPrefs& prefs) {
    const Text options = extras_then_flag(system, prefs);
    if (!extra_safe(options)) {
        return {SessionArgsError::UnsafeOption, {}};
    }
    if (extra_incomplete(system.extra_args) || extra_incomplete(prefs.extra_args)) {
        return {SessionArgsError::ExtraIncomplete, {}};
    }
    Refusal refusal = stream_option_refusal(options);
    if (refusal.error == SessionArgsError::None) {
        refusal.error = app_owned_error(options, prefs);
    }
    return refusal;
}

/* Confirmed radio settings that hold what they may, and whose decode flag is the system's. */
bool
radio_settings_fit(const SystemInput& system) {
    const OptionalText& flag = system.radio.decode_flag;
    return radio_settings_valid(system.radio)
           && (!flag.present || (system.decode_flag.present && flag.text == system.decode_flag.text));
}

/* @p hz in MHz with six decimals. */
Text
megahertz(std::uint32_t hz) {
    const Text rest = number(static_cast<int>(hz % 1000000U));
    return number(static_cast<int>(hz / 1000000U)) + u'.' + Text(6 - rest.size(), u'0') + rest;
}

/* The Hz an end of a range names, 0 for none. */
std::uint32_t
range_hz(const OptionalReal& mhz) {
    const double hz = mhz.value * 1e6;
    return mhz.valid && hz >= 1.0 && hz <= 4294967295.0 ? static_cast<std::uint32_t>(std::llround(hz)) : 0U;
}

/* Whether the app's extra options are what is to be mended about @p error. */
bool
app_extras_at_fault(SessionArgsError error, const TypedStart& start) {
    if (error == SessionArgsError::FixedStreamInput) {
        /* The stream that is named is the first: the system's own come before the app's. */
        return stream_option_refusal(start.system.extra_args).error == SessionArgsError::None
               && stream_option_refusal(start.prefs.extra_args).error != SessionArgsError::None;
    }
    if (error == SessionArgsError::IqCaptureFile) {
        return capture_refusal(start.system, start.prefs).message.id == MessageId::IqCaptureInAppExtras;
    }
    /* They are when they alone are refused so, whatever the system's say. */
    return extra_refusal(SystemInput(), start.prefs).error == error;
}

} // namespace

bool
is_radio(const Text& source) {
    return source == u"usb" || source == u"airspy" || source == u"rtltcp";
}

std::vector<Text>
typed_input_files(const SystemInput& system, const StartPrefs& prefs) {
    const TypedStart start = typed_start(system, prefs);
    std::vector<Text> out = typed_options(start.system, start.prefs).inputs;
    out.erase(std::remove_if(out.begin(), out.end(),
                             [](const Text& input) { return !names_file(from_c_text(input_spec(input))); }),
              out.end());
    return out;
}

Refusal
build_refusal(const SystemInput& system, const StartPrefs& prefs) {
    if (prefs.settings_unread) {
        return {SessionArgsError::SettingsUnread, {}};
    }
    Refusal refusal{app_receiver_error(system, prefs), {}};
    if (refusal.error == SessionArgsError::None) {
        refusal = extra_refusal(system, prefs);
    }
    if (refusal.error == SessionArgsError::None) {
        refusal = stream_file_refusal(system);
    }
    if (refusal.error == SessionArgsError::None) {
        refusal = capture_refusal(system, prefs);
    }
    if (refusal.error != SessionArgsError::None) {
        return refusal;
    }
    if (!prefs.iq_capture_path.empty() && prefs.iq_capture_max_mb <= 0) {
        return {SessionArgsError::IqCaptureRequest, {}};
    }
    return radio_settings_fit(system) ? source_refusal(system, prefs) : Refusal{SessionArgsError::UnsafeOption, {}};
}

Message
refusal_message(const Refusal& refusal) {
    return refusal.message.id != MessageId::None ? refusal.message : error_message(refusal.error);
}

Refusal
preflight(const SystemInput& system, const StartPrefs& prefs) {
    if (prefs.settings_unread) {
        return {SessionArgsError::SettingsUnread, {}};
    }
    TypedStart start = typed_start(system, prefs);
    (void)apply_app_receiver(&start.system.tuner, prefs.app_receiver);
    Refusal refusal{app_receiver_error(start.system, start.prefs), {}};
    if (refusal.error == SessionArgsError::None) {
        refusal = stream_option_refusal(extras_then_flag(start.system, start.prefs));
    }
    if (refusal.error == SessionArgsError::None) {
        refusal = stream_file_refusal(start.system);
    }
    if (refusal.error == SessionArgsError::None) {
        refusal = capture_refusal(start.system, start.prefs);
    }
    return refusal.error == SessionArgsError::None ? source_refusal(start.system, start.prefs) : refusal;
}

const char*
refusal_owner(SessionArgsError error, const SystemInput& system, const StartPrefs& prefs) {
    switch (error) {
        case SessionArgsError::None: return "";
        case SessionArgsError::ReceiverDamaged: return "receiver";
        case SessionArgsError::Endpoint:
        case SessionArgsError::RtlSerial:
        case SessionArgsError::AirspySerial:
        case SessionArgsError::AirspySettings: return system.tuner.app_receiver ? "receiver" : "item";
        case SessionArgsError::ReceiverOptionAppExtras:
        case SessionArgsError::ReceiverArgsAppExtras: return "appExtras";
        case SessionArgsError::ExtraStructure:
            return try_start(system, prefs).fault.field == SessionArgsField::AppExtras ? "appExtras" : "item";
        default: return app_extras_at_fault(error, typed_start(system, prefs)) ? "appExtras" : "item";
    }
}

Message
airspy_ranges_error(const std::vector<SearchRange>& ranges) {
    for (const SearchRange& range : ranges) {
        const std::uint32_t start = range_hz(range.start_mhz);
        const std::uint32_t end = range_hz(range.end_mhz);
        if (range.enabled && !(airspy_tunes(start) && airspy_tunes(end))) {
            return {
                MessageId::AirspyRange,
                {u"Range \u201c" + range.name + u"\u201d (" + megahertz(start) + u" to " + megahertz(end) + u" MHz)"}};
        }
    }
    return {};
}

bool
app_receiver_applies(const Text& source, const AppReceiver& receiver) {
    return (receiver.damaged || !receiver.kind.empty()) && is_radio(source);
}

bool
apply_app_receiver(TunerInput* tuner, const AppReceiver& receiver) {
    if (receiver.damaged || tuner->app_receiver || !app_receiver_applies(tuner->source, receiver)) {
        return false;
    }
    const bool network = receiver.kind == u"rtltcp";
    tuner->source = receiver.kind;
    tuner->source_is_text = true;
    tuner->rtl_serial = receiver.kind == u"usb" ? receiver.rtl_serial : Text();
    tuner->host = network ? receiver.host : Text();
    tuner->port.number = network ? receiver.port : 0;
    tuner->port.valid = tuner->port.number >= 1 && tuner->port.number <= 65535;
    tuner->airspy = receiver.kind == u"airspy" ? receiver.airspy : AirspyInput();
    /* The app's own correction and bias tee on an RTL-SDR, the receiver's bias_tee on an Airspy. */
    tuner->ppm.clear();
    tuner->bias_tee = BiasTeeInput();
    tuner->bias_tee.number = {true, -1};
    tuner->app_receiver = true;
    return true;
}

bool
apply_app_receiver(ScanListInput* list, const AppReceiver& receiver) {
    const bool applied = apply_app_receiver(&list->tuner, receiver);
    if (applied) {
        list->bias_text = number(list->tuner.bias_tee.number.value);
    }
    return applied;
}

OpenedReceiver
opened_receiver(const SystemInput& system) {
    const TunerInput& tuner = system.tuner;
    const bool endpoint = tuner.source == u"rtltcp" || tuner.source == u"tcp";
    OpenedReceiver opened;
    opened.source = tuner.source;
    if (tuner.source == u"usb") {
        opened.serial = tuner.rtl_serial;
    } else if (tuner.source == u"airspy" && tuner.airspy.settings[0].present) {
        opened.serial = tuner.airspy.settings[0].text;
    }
    opened.host = endpoint ? trim(tuner.host) : Text();
    opened.port = endpoint || tuner.source == u"udp" ? tuner.port.number : 0;
    if (tuner.source == u"file") {
        opened.file_path.present = true;
        opened.file_path.text = system.file_path;
    }
    return opened;
}

} // namespace dsd_session
