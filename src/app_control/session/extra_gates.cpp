// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <iterator>
#include <string>
#include <vector>

#include "option_walk.h"
#include "start_parts.h"
#include "text_rules.h"

namespace dsd_session {

namespace {

bool
starts_with(const Text& word, const Text& beginning) {
    return word.compare(0, beginning.size(), beginning) == 0;
}

/* Whether @p word is the option @p name, alone or as "name=value". */
bool
names_option(const Text& word, const Text& name) {
    return starts_with(word, name) && (word.size() == name.size() || word[name.size()] == u'=');
}

/* The options of a field that is read as it stands. */
std::vector<Text>
option_names(const Text& options) {
    return read_options(words(options)).names;
}

/* Several short options in one word. The first that takes a value has the rest of the word for it. */
bool
is_group(const Text& word) {
    return word.size() > 2 && word[0] == u'-' && word[1] != u'-' && !short_option_takes_value(word[1]);
}

/* The words a start gets from each typed field. */
struct TypedFields {
    std::vector<Text> decode_flag;
    std::vector<Text> system;
    std::vector<Text> app;
};

TypedFields
typed_fields(const SystemInput& system, const Text& app_extra_args) {
    TypedFields fields;
    fields.decode_flag = typed_words(system.decode_flag.text);
    /* The two fields of extra options are joined before they are trimmed. A word is the field's it starts in: the
       system's are as many as stand before a word that is surely not. */
    const Text first = typed_text(system.extra_args) + u' ';
    const std::vector<Text> extras = words(trim(first + typed_text(app_extra_args)));
    const std::size_t count = std::min(words(trim(first + u'x')).size() - 1, extras.size());
    const auto app = extras.begin() + static_cast<std::ptrdiff_t>(count);
    fields.system.assign(extras.begin(), app);
    fields.app.assign(app, extras.end());
    return fields;
}

Text
line_of(const std::vector<Text>& given) {
    Text line;
    for (const Text& word : given) {
        line += line.empty() ? word : u' ' + word;
    }
    return line;
}

std::vector<Text>
joined(std::vector<Text> first, const std::vector<Text>& second) {
    first.insert(first.end(), second.begin(), second.end());
    return first;
}

/* An input that opens no receiver: MBE files, an I/Q replay, M17 over UDP, or one of the two generators. */
bool
chooses_other_input(const OptionReading& reading) {
    return any_named(reading.names, {u"-r", u"--iq-replay"})
           || std::any_of(reading.modes.begin(), reading.modes.end(),
                          [](const Text& mode) { return mode[0] == u'U' || mode[0] == u'B' || mode[0] == u'P'; });
}

/* Whether @p given chooses the input, or replaces the serial of an Airspy. An -i without its value counts: it would take
   what a start writes next. */
bool
chooses_receiver(const std::vector<Text>& given, const Text& kind) {
    const OptionReading reading = read_options(given);
    return any_named(reading.names, {u"-i"}) || chooses_other_input(reading)
           || (kind == u"airspy" && any_named(reading.names, {u"--airspy-serial"}));
}

} // namespace

bool
any_named(const std::vector<Text>& given, std::initializer_list<const char16_t*> names) {
    return std::any_of(given.begin(), given.end(), [&names](const Text& word) {
        return std::any_of(names.begin(), names.end(),
                           [&word](const char16_t* name) { return names_option(word, name); });
    });
}

bool
chooses_input(const std::vector<Text>& given) {
    const OptionReading reading = read_options(given);
    return chooses_other_input(reading)
           || (!reading.inputs.empty() && !from_c_text(c_text(reading.inputs.back())).empty());
}

bool
selects_mode(const Text& decode_flag, char16_t mode) {
    const std::vector<Text> modes = read_options(typed_words(decode_flag)).modes;
    return !modes.empty() && modes.back()[0] == mode;
}

TypedStart
typed_start(const SystemInput& system, const StartPrefs& prefs) {
    const TypedFields fields = typed_fields(system, prefs.extra_args);
    TypedStart start{system, prefs};
    start.system.decode_flag.text = line_of(fields.decode_flag);
    start.system.extra_args = line_of(fields.system);
    start.prefs.extra_args = line_of(fields.app);
    start.system.radio.decode_flag.text = line_of(typed_words(system.radio.decode_flag.text));
    return start;
}

bool
extra_safe(const Text& options) {
    /* A hold is for one start. Extra options are saved and would hold every later one. */
    const std::vector<Text> split = words(options);
    return std::none_of(split.begin(), split.end(), is_group)
           && !any_named(split, {u"--show-keys", u"--trunk-scan-hold"});
}

bool
scan_extra_safe(const Text& options) {
    /* Every option that begins with one of these, with its value attached or not. */
    static const char16_t* const kOwned[] = {u"-C",
                                             u"-Y",
                                             u"-T",
                                             u"-i",
                                             u"-f",
                                             u"-m",
                                             u"--trunk-scan",
                                             u"--p25-bandplan",
                                             u"--iq-replay",
                                             u"--scan-voice-only",
                                             u"--no-scan-voice-only",
                                             u"--scan-skip-silent",
                                             u"--no-scan-skip-silent"};
    const std::vector<Text> split = words(options);
    return extra_safe(options) && std::none_of(split.begin(), split.end(), [](const Text& word) {
               /* The list decides whether silent channels are skipped, not how long the check listens. */
               return !names_option(word, u"--scan-skip-silent-ms")
                      && std::any_of(std::begin(kOwned), std::end(kOwned),
                                     [&word](const char16_t* owned) { return starts_with(word, owned); });
           });
}

bool
extra_incomplete(const Text& options) {
    return options_incomplete(words(options));
}

SessionArgsError
recording_extra_error(const Text& options, bool record_calls, bool no_storage) {
    const std::vector<Text> names = option_names(options);
    if (any_named(names, {u"-7", u"--wav-journal", u"--rdio-api-delete-after-upload"})) {
        return SessionArgsError::CallRecordingOption;
    }
    if (record_calls && any_named(names, {u"-w"})) {
        return SessionArgsError::CallRecordingStaticWav;
    }
    return no_storage && any_named(names, {u"-P"}) ? SessionArgsError::CallRecordingNoStorage : SessionArgsError::None;
}

SessionArgsError
window_extra_error(const Text& options) {
    const bool owned = any_named(option_names(options), {u"-N",
                                                         u"-o",
                                                         u"-h",
                                                         u"-O",
                                                         u"--frontend",
                                                         u"--config",
                                                         u"--no-config",
                                                         u"--profile",
                                                         u"--strict-config",
                                                         u"--print-config",
                                                         u"--validate-config",
                                                         u"--dump-config-template",
                                                         u"--list-profiles",
                                                         u"--interactive-setup",
                                                         u"--iq-info",
                                                         u"--rtl-list",
                                                         u"--airspy-list",
                                                         u"--calc-lcn",
                                                         u"--api",
                                                         u"--api-bind",
                                                         u"--api-token",
                                                         u"--api-token-file"});
    return owned ? SessionArgsError::WindowOption : SessionArgsError::None;
}

SessionArgsError
capture_extra_error(const Text& options) {
    return any_named(option_names(options), {u"--iq-capture", u"--iq-capture-format", u"--iq-capture-max-mb"})
               ? SessionArgsError::IqCaptureOption
               : SessionArgsError::None;
}

bool
extra_sets_pause_hold(const Text& extra_args) {
    return any_named(option_names(typed_text(extra_args)), {u"--analog-record-max-gap-ms"});
}

bool
extra_sets_preroll(const Text& extra_args) {
    return any_named(option_names(typed_text(extra_args)), {u"--analog-record-preroll-ms"});
}

Text
scan_extras(const Text& extra_args) {
    return line_of(words(typed_text(extra_args)));
}

MessageId
receiver_option_conflict(const SystemInput& system, const Text& kind, const Text& app_extra_args) {
    const TypedFields fields = typed_fields(system, app_extra_args);
    if (chooses_receiver(fields.decode_flag, kind)) {
        return MessageId::ReceiverChosenDecode;
    }
    if (chooses_receiver(fields.system, kind)) {
        return MessageId::ReceiverChosenExtras;
    }
    if (chooses_receiver(fields.app, kind)) {
        return MessageId::ReceiverChosenAppExtras;
    }
    /* A start writes the extra options one after the other, so an option can begin in one and end in the other. */
    const std::vector<Text> extras = joined(fields.system, fields.app);
    return chooses_receiver(extras, kind) || chooses_input(joined(fields.decode_flag, extras))
               ? MessageId::ReceiverChosenExtras
               : MessageId::None;
}

SessionArgsError
app_owned_error(const Text& options, const StartPrefs& prefs) {
    SessionArgsError error = capture_extra_error(options);
    if (error == SessionArgsError::None) {
        error = recording_extra_error(options, prefs.record_calls, prefs.recording_unavailable);
    }
    if (error != SessionArgsError::None || !(prefs.desktop_window || prefs.library_start)
        || window_extra_error(options) == SessionArgsError::None) {
        return error;
    }
    return prefs.desktop_window ? SessionArgsError::WindowOption : SessionArgsError::HostOption;
}

SessionArgsError
receiver_words_error(const std::vector<Text>& given, SessionArgsError input, SessionArgsError hides) {
    /* The input first: the file of "-r calls.mbe" is no stray word to report. */
    if (chooses_other_input(read_options(given))) {
        return input;
    }
    return hides_what_follows(given) ? hides : SessionArgsError::None;
}

SessionArgsError
app_receiver_options_error(const SystemInput& system, const Text& app_extra_args) {
    const TypedFields fields = typed_fields(system, app_extra_args);

    const struct {
        const std::vector<Text>& words;
        SessionArgsError input;
        SessionArgsError hides;
    } rows[] = {
        {fields.decode_flag, SessionArgsError::ReceiverOptionDecode, SessionArgsError::ReceiverArgsDecode},
        {fields.system, SessionArgsError::ReceiverOptionExtras, SessionArgsError::ReceiverArgsExtras},
        {fields.app, SessionArgsError::ReceiverOptionAppExtras, SessionArgsError::ReceiverArgsAppExtras},
    };

    for (const auto& row : rows) {
        const SessionArgsError error = receiver_words_error(row.words, row.input, row.hides);
        if (error != SessionArgsError::None) {
            return error;
        }
    }
    return SessionArgsError::None;
}

MessageId
capture_route_error(const SystemInput& system, const Text& app_extra_args) {
    if (!is_radio(system.tuner.source)) {
        return MessageId::CaptureNeedsRadio;
    }
    if (!trim(system.extra_args).empty()) {
        return MessageId::CaptureExtras;
    }
    if (!trim(app_extra_args).empty()) {
        return MessageId::CaptureAppExtras;
    }
    const std::vector<Text> flags = capture_decode_flags();
    return std::find(flags.begin(), flags.end(), system.decode_flag.text) != flags.end() ? MessageId::None
                                                                                         : MessageId::CaptureDecodeMode;
}

std::vector<Text>
capture_decode_flags() {
    return {u"", u"-ft", u"-mq", u"-fs", u"-fi", u"-fn", u"-fm", u"-fd", u"-fy", u"-fz", u"-fT", u"-fA", u"-fM"};
}

int
requested_bandwidth_khz(const Text& decode_flag, int system_khz, int app_khz) {
    const int fallback = selects_mode(decode_flag, u'T') ? DSD_TETRA_DSP_BW_KHZ : app_khz;
    return system_khz > 0 ? system_khz : fallback;
}

int
effective_bandwidth_khz(const Text& decode_flag, const Text& source, int system_khz, int app_khz) {
    return dsp_bandwidth_khz(source, requested_bandwidth_khz(decode_flag, system_khz, app_khz));
}

SessionArgsError
tetra_rate_error(const Text& decode_flag, const Text& source, int system_khz, int app_khz) {
    return selects_mode(decode_flag, u'T')
                   && !tetra_runs_on(source, effective_bandwidth_khz(decode_flag, source, system_khz, app_khz))
               ? SessionArgsError::TetraRate
               : SessionArgsError::None;
}

SessionArgsError
am_bandwidth_error(const Text& source, int system_khz, int app_khz) {
    return am_fits_bandwidth(source, system_khz > 0 ? system_khz : app_khz) ? SessionArgsError::None
                                                                            : SessionArgsError::AmBandwidth;
}

} // namespace dsd_session
