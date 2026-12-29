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
#include <dsd-neo/core/airspy_config.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/runtime/airspy_config.h>
#include <dsd-neo/runtime/input_spec.h>
#include <iterator>
#include <string>

#include "text_rules.h"

namespace dsd_session {

namespace {

constexpr std::uint32_t kAirspyMinHz = 24000000U;
constexpr std::uint32_t kAirspyMaxHz = 1700000000U;

/* What the decoder's rtl_tcp and TCP host fields both hold beside their terminator. */
constexpr std::size_t kHostMax =
    (sizeof(dsd_opts::rtltcp_hostname) < sizeof(dsd_opts::tcp_hostname) ? sizeof(dsd_opts::rtltcp_hostname)
                                                                        : sizeof(dsd_opts::tcp_hostname))
    - 1U;

} // namespace

bool
rtl_serial_valid(const Text& serial) {
    /* The C check would take a NUL for the end of the serial. */
    return serial.find(u'\0') == Text::npos && dsd_rtl_serial_is_valid(c_text(serial).c_str()) != 0;
}

bool
airspy_serial_valid(const Text& serial) {
    return serial.empty() || (serial.size() == 16 && serial.find_first_not_of(u"0123456789ABCDEFabcdef") == Text::npos);
}

MessageId
endpoint_error(const Text& host, const PortInput& port) {
    const Text name = trim(host);
    if (name.empty() || name.size() > kHostMax
        || name.find_first_not_of(u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") != Text::npos) {
        return MessageId::EndpointHost;
    }
    return port.valid ? MessageId::None : MessageId::EndpointPort;
}

Text
airspy_value(const Text& key, const Text& value) {
    Text text = lower_ascii(trim(value));
    if (key == u"gain_mode") {
        return text;
    }
    if (key == u"sample_rate" && text == u"auto") {
        return u"0";
    }
    if (key == u"lna_agc" || key == u"mixer_agc" || key == u"bias_tee") {
        if (text == u"true" || text == u"on" || text == u"yes") {
            return u"1";
        }
        if (text == u"false" || text == u"off" || text == u"no") {
            return u"0";
        }
    }
    std::int64_t whole = 0;
    return parse_int64(text, &whole) ? from_c_text(std::to_string(whole)) : value;
}

MessageId
airspy_error(const AirspyInput& airspy) {
    if (airspy.settings[0].present && !(airspy.serial_is_text && airspy_serial_valid(airspy.settings[0].text))) {
        return MessageId::AirspySerial;
    }
    dsd_airspy_config config;
    dsd_airspy_config_defaults(&config);
    for (std::size_t i = 0; i < kAirspyKeyCount; ++i) {
        if (!airspy.settings[i].present) {
            continue;
        }
        const std::string key = std::string("airspy_") + kAirspyKeys[i];
        const std::string value = c_text(airspy.settings[i].text);
        if (value.find('\0') != std::string::npos || dsd_airspy_config_set(&config, key.c_str(), value.c_str()) != 0) {
            return MessageId::CheckAirspySettings;
        }
    }
    return dsd_airspy_config_valid(&config) != 0 ? MessageId::None : MessageId::CheckAirspySettings;
}

AirspyInput
airspy_defaults() {
    dsd_airspy_config config;
    dsd_airspy_config_defaults(&config);
    const char* mode = config.gain_mode == DSD_AIRSPY_LINEARITY ? "linearity"
                       : config.gain_mode == DSD_AIRSPY_MANUAL  ? "manual"
                                                                : "sensitivity";
    /* In the order of kAirspyKeys, after the serial. */
    const std::string values[kAirspyKeyCount - 1] = {
        std::to_string(config.sample_rate),      mode,
        std::to_string(config.sensitivity_gain), std::to_string(config.linearity_gain),
        std::to_string(config.lna_gain),         std::to_string(config.mixer_gain),
        std::to_string(config.vga_gain),         std::to_string(config.lna_agc),
        std::to_string(config.mixer_agc),        std::to_string(config.bias_tee)};
    AirspyInput defaults;
    std::transform(std::begin(values), std::end(values), std::begin(defaults.settings) + 1,
                   [](const std::string& value) {
                       OptionalText setting;
                       setting.present = true;
                       setting.text = from_c_text(value);
                       return setting;
                   });
    return defaults;
}

bool
airspy_tunes(std::uint32_t hz) {
    return hz >= kAirspyMinHz && hz <= kAirspyMaxHz;
}

Text
receiver_identity(const TunerInput& tuner, const Text& file_path) {
    const Text& source = tuner.source;
    if (source == u"airspy") {
        const OptionalText& serial = tuner.airspy.settings[0];
        return source + u'|' + (serial.present ? upper_ascii(serial.text) : Text());
    }
    /* An RTL-SDR's serial counts as it is written. Without one the source stands alone. */
    if (source == u"usb" && !tuner.rtl_serial.empty()) {
        return source + u'|' + tuner.rtl_serial;
    }
    if (source == u"rtltcp" || source == u"tcp") {
        return source + u'|' + lower_ascii(trim(tuner.host)) + u':' + number(tuner.port.number);
    }
    if (source == u"udp") {
        return source + u'|' + number(tuner.port.number);
    }
    return source == u"file" ? source + u'|' + file_path : source;
}

} // namespace dsd_session
