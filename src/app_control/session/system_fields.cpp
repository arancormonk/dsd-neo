// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_mode.h>
#include <dsd-neo/runtime/freq_parse.h>
#include <dsd-neo/runtime/squelch.h>
#include <dsd-neo/runtime/tetra_rate.h>
#include <iterator>
#include <string>
#include <vector>

#include "text_rules.h"

namespace dsd_session {

namespace {

constexpr const char16_t* kDigits = u"0123456789";

/* Whether @p text is made of the characters of @p set alone; an empty one is not. */
bool
made_of(const Text& text, const char16_t* set) {
    return !text.empty() && text.find_first_not_of(set) == Text::npos;
}

/* The -i spec type a radio @p source opens, which the engine's rate policy goes by; null for a source with no DSP
   rate. */
const char*
radio_spec_type(const Text& source) {
    if (source == u"usb") {
        return "rtl";
    }
    if (source == u"rtltcp") {
        return "rtltcp";
    }
    return source == u"airspy" ? "airspy" : nullptr;
}

/* The DSP rate a radio @p source asked for @p requested_khz runs at; rate 0 for a source with none. */
dsd_input_dsp_rate
radio_dsp_rate(const Text& source, int requested_khz) {
    const char* spec = radio_spec_type(source);
    if (spec == nullptr) {
        return dsd_input_dsp_rate{DSD_ANALOG_RATE_RTL_BW, 0};
    }
    return dsd_input_dsp_rate_for(spec, AUDIO_IN_RTL, 0, dsp_bandwidth_khz(source, requested_khz));
}

bool
decimal_key_valid(const Text& value, int max) {
    int key = 0;
    return made_of(value, kDigits) && parse_int(value, &key) && key <= max;
}

bool
hex_key_width_valid(const Text& type, const Text& hex) {
    const std::size_t size = hex.size();
    if (type == u"rc4") {
        return size <= 16;
    }
    if (type == u"hex") {
        return size == 10 || size == 32 || size == 64;
    }
    /* The M17 types: a key of zeros is none. */
    const bool width = type == u"m17Aes" ? size == 32 || size == 48 || size == 64 : size == 2 || size == 4 || size == 6;
    return width && !made_of(hex, u"0");
}

/* The ending with its length, which a text made of it would have to count. */
template <std::size_t Size>
bool
ends_with(const Text& text, const char16_t (&ending)[Size]) {
    constexpr std::size_t kLength = Size - 1;
    return text.size() >= kLength && text.compare(text.size() - kLength, kLength, ending, kLength) == 0;
}

} // namespace

std::uint32_t
freq_hz(const Text& freq_mhz) {
    const Text text = trim(freq_mhz);
    double mhz = 0.0;
    return parse_real(text, &mhz) && mhz > 0.0 ? dsd_parse_freq_hz((c_text(text) + 'M').c_str()) : 0U;
}

int
dsp_bandwidth_khz(const Text& source, int requested_khz) {
    if (source == u"airspy" && requested_khz > 0 && requested_khz <= DSD_ANALOG_AIRSPY_DSP_BW_MAX_KHZ) {
        return dsd_analog_rtl_dsp_bw_nearest(requested_khz, DSD_ANALOG_AIRSPY_DSP_BW_MAX_KHZ);
    }
    return radio_spec_type(source) != nullptr ? dsd_analog_rtl_dsp_bw_or_default(requested_khz) : requested_khz;
}

bool
analog_width_fits(const Text& source, int requested_khz, int kind, int width_hz, Text* why) {
    const dsd_input_dsp_rate rate = radio_dsp_rate(source, requested_khz);
    char reason[DSD_ANALOG_ERROR_TEXT_MAX] = {};
    if (rate.rate_hz <= 0
        || dsd_analog_width_check_at(kind, width_hz, rate.rate_hz, rate.source, reason, sizeof reason) == 0) {
        return true;
    }
    if (why != nullptr) {
        *why = from_c_text(reason);
    }
    return false;
}

bool
am_fits_bandwidth(const Text& source, int bandwidth_khz) {
    return analog_width_fits(source, bandwidth_khz, DSD_ANALOG_DEMOD_AM,
                             dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM), nullptr);
}

Text
am_bandwidth_choices() {
    char fits[64] = {};
    (void)dsd_analog_width_fitting_rtl_bandwidths(dsd_analog_width_default_hz(DSD_ANALOG_DEMOD_AM), fits, sizeof fits);
    return from_c_text(fits);
}

bool
tetra_runs_on(const Text& source, int bandwidth_khz) {
    return radio_spec_type(source) == nullptr
           || dsd_tetra_dsp_rate_runs(radio_dsp_rate(source, bandwidth_khz).rate_hz) != 0;
}

bool
key_type_hex(const Text& type) {
    return type == u"hex" || type == u"rc4" || type == u"m17Scrambler" || type == u"m17Aes";
}

Text
key_hex_digits(const Text& value) {
    Text key;
    key.reserve(value.size());
    std::copy_if(value.begin(), value.end(), std::back_inserter(key),
                 [](char16_t unit) { return !is_blank(unit) && unit != u'-' && unit != u':'; });
    return key.compare(0, 2, u"0x") == 0 || key.compare(0, 2, u"0X") == 0 ? key.substr(2) : key;
}

Text
key_hex_normalize(const Text& value) {
    const Text digits = upper_ascii(key_hex_digits(value));
    Text key;
    key.reserve(digits.size());
    for (const char16_t unit : digits) {
        if (unit == u'\uFB00') {
            key += u"FF";
        } else {
            key += unit;
        }
    }
    return key;
}

Text
key_value_normalize(const Text& type, const Text& value) {
    return key_type_hex(type) ? key_hex_normalize(value) : trim(value);
}

bool
key_valid(const Text& type, const Text& value) {
    if (type.empty()) {
        return value.empty();
    }
    const Text key = key_value_normalize(type, value);
    if (type == u"basic" || type == u"scrambler") {
        return decimal_key_valid(key, type == u"basic" ? 255 : 32767);
    }
    return key_type_hex(type) && made_of(key, u"0123456789ABCDEF") && hex_key_width_valid(type, key);
}

MessageId
key_protocol_error(const Text& protocol, const Text& type, const Text& value) {
    if (type != u"hex") {
        return MessageId::None;
    }
    const std::size_t width = key_hex_normalize(value).size();
    /* 10 digits are a Hytera key. */
    if (protocol == u"p25" && width == 10) {
        return MessageId::KeyP25Aes;
    }
    return protocol == u"nxdn" && width > 0 && width != 64 ? MessageId::KeyNxdnAes : MessageId::None;
}

SessionArgsError
key_fields_error(const SystemInput& system) {
    static const struct {
        const char16_t* type;
        SessionArgsError error;
    } kTypes[] = {{u"basic", SessionArgsError::KeyBasic},
                  {u"hex", SessionArgsError::KeyHex},
                  {u"rc4", SessionArgsError::KeyRc4},
                  {u"scrambler", SessionArgsError::KeyScrambler},
                  {u"m17Scrambler", SessionArgsError::KeyM17Scrambler},
                  {u"m17Aes", SessionArgsError::KeyM17Aes}};

    if ((!system.key_type.empty() || !system.key_value.empty()) && !system.key_csv.empty()) {
        return SessionArgsError::KeyConflict;
    }
    if (!key_valid(system.key_type, system.key_value)) {
        const auto* const row = std::find_if(std::begin(kTypes), std::end(kTypes),
                                             [&system](const auto& known) { return system.key_type == known.type; });
        return row == std::end(kTypes) ? SessionArgsError::KeyType : row->error;
    }
    const OptionalInt& force = system.force_key;
    return force.valid && force.value >= 0 && force.value <= 2 ? SessionArgsError::None : SessionArgsError::ForceKey;
}

bool
profile_compatible(const SystemInput& system) {
    /* -mq is the P25 simulcast preset. A flag of none of these takes any profile: ProVoice (-fp) has no protocol of its
       own, and dPMR (-fm) also uses an NXDN profile's scrambler. */
    static const struct {
        const char16_t* flag;
        const char16_t* protocol;
    } kPresets[] = {{u"-ft", u"p25"},  {u"-f1", u"p25"},  {u"-f2", u"p25"}, {u"-mq", u"p25"},   {u"-fs", u"dmr"},
                    {u"-fi", u"nxdn"}, {u"-fn", u"nxdn"}, {u"-fz", u"m17"}, {u"-fd", u"dstar"}, {u"-fy", u"ysf"}};

    const Text& protocol = system.profile.protocol;
    if (protocol.empty() || protocol == u"mixed" || system.profile.legacy) {
        return true;
    }
    const auto* const preset = std::find_if(std::begin(kPresets), std::end(kPresets), [&system](const auto& row) {
        return system.decode_flag.text.find(row.flag) != Text::npos;
    });
    return preset == std::end(kPresets) || protocol == preset->protocol;
}

int
decode_mode_for_flag(const Text& flag) {
    /* Parted by the space alone, not by any white space. */
    for (std::size_t begin = 0; begin < flag.size();) {
        const std::size_t end = std::min(flag.find(u' ', begin), flag.size());
        dsdneoUserDecodeMode mode = DSDCFG_MODE_UNSET;
        if (end - begin == 3 && flag.compare(begin, 2, u"-f") == 0 && flag[begin + 2] < 0x80
            && dsd_decode_mode_from_cli_preset(static_cast<char>(flag[begin + 2]), &mode) == 0) {
            return mode;
        }
        begin = end + 1;
    }
    return trim(flag).empty() ? DSDCFG_MODE_AUTO : -1;
}

bool
squelch_default_valid(const Text& setting) {
    if (setting == u"off") {
        return true;
    }
    const std::size_t plus = setting.find(u'+');
    if (plus == Text::npos || (setting.compare(0, plus, u"auto") != 0 && setting.compare(0, plus, u"noise") != 0)) {
        return false;
    }
    /* No sign, no leading zero, nothing after it. */
    const Text margin = setting.substr(plus + 1);
    int db = 0;
    return made_of(margin, kDigits) && margin[0] != u'0' && parse_int(margin, &db) && db >= DSD_SQUELCH_MARGIN_MIN_DB
           && db <= DSD_SQUELCH_MARGIN_MAX_DB;
}

bool
squelch_valid(const Text& setting) {
    /* One newline at the end passes here and in the parser. */
    const Text word = !setting.empty() && setting.back() == u'\n' ? setting.substr(0, setting.size() - 1) : setting;
    dsd_squelch_setting parsed{};
    return made_of(word, u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.+-")
           && dsd_squelch_setting_parse(c_text(setting).c_str(), &parsed, nullptr, 0) == 0;
}

bool
radio_settings_valid(const RadioInput& radio) {
    if (!radio.given) {
        return true;
    }
    if (!radio.is_map || radio.unknown_key) {
        return false;
    }
    const Text& flag = radio.decode_flag.text;
    const Text& modulation = radio.modulation.text;
    const bool flag_valid =
        flag.empty() || (flag.size() == 3 && flag.compare(0, 2, u"-f") == 0 && decode_mode_for_flag(flag) >= 0);
    const bool modulation_valid =
        !radio.modulation.present || modulation == u"0" || modulation == u"1" || modulation == u"2";
    return flag_valid && modulation_valid && (!radio.squelch.present || squelch_valid(radio.squelch.text));
}

std::vector<Text>
radio_settings_args(const RadioInput& radio) {
    std::vector<Text> args;
    if (radio.decode_flag.present) {
        /* A preset chosen live drops a modulation locked before it, and so does this one. */
        args.emplace_back(u"-ma");
        args.push_back(radio.decode_flag.text.empty() ? Text(u"-fa") : radio.decode_flag.text);
    }
    if (radio.modulation.present && radio.modulation_number >= 0 && radio.modulation_number <= 2) {
        static const char16_t* const kFlags[] = {u"-mc", u"-mq", u"-mg"};
        args.emplace_back(kFlags[radio.modulation_number]);
    }
    if (radio.squelch.present) {
        args.emplace_back(u"--squelch");
        args.push_back(radio.squelch.text);
    }
    return args;
}

bool
iq_capture_name(const Text& path) {
    Text name = lower_ascii(path.substr(path.find_last_of(u"/\\") + 1));
    /* The long s is an s in another case too. */
    std::replace(name.begin(), name.end(), u'\u017F', u's');
    return ends_with(name, u".iq") || ends_with(name, u".iq.json");
}

} // namespace dsd_session
