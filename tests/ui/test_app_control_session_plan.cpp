// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The session plan's field rules and sentences, by fixed examples and without Qt.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/config.h>
#include <string>
#include <vector>

namespace {

void
expect(bool condition, int line) {
    if (!condition) {
        DSD_FPRINTF(stderr, "session plan assertion failed at line %d\n", line);
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

using dsd_session::MessageId;
using dsd_session::OptionalText;
using dsd_session::SessionArgsError;
using dsd_session::Text;

OptionalText
given(const Text& text) {
    OptionalText out;
    out.present = true;
    out.text = text;
    return out;
}

void
test_receivers() {
    using dsd_session::airspy_serial_valid;
    using dsd_session::endpoint_error;
    using dsd_session::rtl_serial_valid;
    check(rtl_serial_valid(u"1090") && !rtl_serial_valid(u"") && !rtl_serial_valid(u"A:1"));
    check(!rtl_serial_valid(Text(u"A\0B", 3)));
    check(airspy_serial_valid(u"") && airspy_serial_valid(u"0123456789abcDEF") && !airspy_serial_valid(u"0123"));

    dsd_session::PortInput port;
    check(endpoint_error(u"a b", port) == MessageId::EndpointHost);
    check(endpoint_error(u" 192.0.2.1 ", port) == MessageId::EndpointPort);
    port.valid = true;
    check(endpoint_error(u" 192.0.2.1 ", port) == MessageId::None);
    check(endpoint_error(Text(1023, u'a'), port) == MessageId::None);
    check(endpoint_error(Text(1024, u'a'), port) == MessageId::EndpointHost);

    dsd_session::TunerInput tuner;
    tuner.source = u"rtltcp";
    tuner.host = u" Radio.Example ";
    tuner.port.number = 1234;
    check(dsd_session::receiver_identity(tuner, u"") == u"rtltcp|radio.example:1234");
    tuner.source = u"usb";
    check(dsd_session::receiver_identity(tuner, u"") == u"usb");
    tuner.source = u"file";
    check(dsd_session::receiver_identity(tuner, u"a.wav") == u"file|a.wav");
}

void
test_airspy() {
    using dsd_session::airspy_error;
    using dsd_session::airspy_value;
    check(airspy_value(u"sample_rate", u" Auto") == u"0");
    check(airspy_value(u"bias_tee", u"Yes") == u"1" && airspy_value(u"lna_gain", u"yes") == u"yes");
    check(airspy_value(u"gain_mode", u" Manual ") == u"manual");
    check(airspy_value(u"vga_gain", u" +07 ") == u"7");

    dsd_session::AirspyInput airspy = dsd_session::airspy_defaults();
    check(!airspy.settings[0].present && airspy.settings[2].text == u"sensitivity");
    check(airspy_error(airspy) == MessageId::None);
    airspy.settings[1] = given(u"10000001");
    check(airspy_error(airspy) == MessageId::CheckAirspySettings);
    airspy.settings[0] = given(u"0123456789ABCDEF");
    check(airspy_error(airspy) == MessageId::AirspySerial);
    airspy.serial_is_text = true;
    airspy.settings[1] = given(u"2500000");
    check(airspy_error(airspy) == MessageId::None);
    check(!dsd_session::airspy_tunes(23999999U) && dsd_session::airspy_tunes(24000000U));
}

void
test_frequency_and_bandwidth() {
    using dsd_session::dsp_bandwidth_khz;
    using dsd_session::freq_hz;
    check(freq_hz(u" +155.5 ") == 155500000U && freq_hz(u"1.555e2") == 155500000U);
    check(freq_hz(u"155.5M") == 0U && freq_hz(u"-1") == 0U && freq_hz(u"5000") == 0U);
    check(dsp_bandwidth_khz(u"usb", 36) == 48 && dsp_bandwidth_khz(u"airspy", 25) == 24);
    check(dsp_bandwidth_khz(u"airspy", 100) == 48 && dsp_bandwidth_khz(u"udp", 36) == 36);
    check(!dsd_session::am_fits_bandwidth(u"usb", 6) && dsd_session::am_fits_bandwidth(u"usb", 8));
    check(dsd_session::tetra_runs_on(u"rtltcp", 72) && !dsd_session::tetra_runs_on(u"rtltcp", 48));
    check(dsd_session::tetra_runs_on(u"file", 48));
    Text why;
    check(!dsd_session::analog_width_fits(u"usb", 4, DSD_ANALOG_DEMOD_FM, 25000, &why) && !why.empty());
}

void
test_keys() {
    using dsd_session::key_hex_normalize;
    using dsd_session::key_protocol_error;
    using dsd_session::key_valid;
    check(key_hex_normalize(u" 0x12-ab:\u00A0\uFB00") == u"12ABFF");
    check(key_valid(u"", u"") && !key_valid(u"", u"1") && !key_valid(u"other", u"1"));
    check(key_valid(u"basic", u" 255 ") && !key_valid(u"basic", u"256") && !key_valid(u"basic", u"+5"));
    check(key_valid(u"scrambler", u"32767") && !key_valid(u"scrambler", u"32768"));
    check(key_valid(u"rc4", u"1") && !key_valid(u"rc4", Text(17, u'1')));
    check(key_valid(u"hex", Text(10, u'0')) && !key_valid(u"hex", Text(11, u'0')));
    check(key_valid(u"m17Scrambler", u"0001") && !key_valid(u"m17Scrambler", u"0000"));
    check(key_valid(u"m17Aes", Text(48, u'a')) && !key_valid(u"m17Aes", Text(48, u'0')));
    check(key_protocol_error(u"p25", u"hex", Text(10, u'1')) == MessageId::KeyP25Aes);
    check(key_protocol_error(u"nxdn", u"hex", Text(32, u'1')) == MessageId::KeyNxdnAes);
    check(key_protocol_error(u"dmr", u"hex", Text(10, u'1')) == MessageId::None);

    dsd_session::SystemInput system;
    system.profile.protocol = u"p25";
    system.decode_flag = given(u"-fs");
    check(!dsd_session::profile_compatible(system));
    system.decode_flag = given(u"-f1 -mq");
    check(dsd_session::profile_compatible(system));
    system.decode_flag = given(u"-fp");
    check(dsd_session::profile_compatible(system));
}

void
test_radio_settings() {
    using dsd_session::decode_mode_for_flag;
    using dsd_session::radio_settings_args;
    using dsd_session::radio_settings_valid;
    using dsd_session::squelch_default_valid;
    check(decode_mode_for_flag(u"-mq -fs") == DSDCFG_MODE_DMR && decode_mode_for_flag(u"-mq") == -1);
    check(decode_mode_for_flag(u" ") == DSDCFG_MODE_AUTO);
    check(squelch_default_valid(u"auto+30") && !squelch_default_valid(u"auto+31"));
    check(!squelch_default_valid(u"noise+10\n") && !squelch_default_valid(u"-60"));
    check(dsd_session::squelch_valid(u"-60.5") && !dsd_session::squelch_valid(u"auto + 5"));

    dsd_session::RadioInput radio;
    check(radio_settings_valid(radio) && radio_settings_args(radio).empty());
    radio.given = true;
    check(!radio_settings_valid(radio));
    radio.is_map = true;
    radio.decode_flag = given(u"");
    radio.modulation = given(u"1");
    radio.squelch = given(u"auto+12");
    check(radio_settings_valid(radio));
    /* The number is written, whatever the text says. */
    radio.modulation_number = 2;
    check((radio_settings_args(radio) == std::vector<Text>{u"-ma", u"-fa", u"-mg", u"--squelch", u"auto+12"}));
    radio.decode_flag = given(u"   ");
    check(!radio_settings_valid(radio));

    check(dsd_session::iq_capture_name(u"a/b.IQ") && dsd_session::iq_capture_name(u"b.iq.j\u017Fon"));
    check(!dsd_session::iq_capture_name(u"b.iq/c.wav"));
}

void
test_messages() {
    using dsd_session::error_code;
    using dsd_session::error_message;
    using dsd_session::message_source;
    using dsd_session::message_text;
    check(std::strcmp(message_source(MessageId::None), "") == 0);
    for (int id = 1; id <= static_cast<int>(dsd_session::MessageIdLast); ++id) {
        check(std::strlen(message_source(static_cast<MessageId>(id))) > 10);
    }
    check(error_message(SessionArgsError::None).id == MessageId::None);
    check(std::strcmp(error_code(SessionArgsError::None), "") == 0);
    check(std::strcmp(error_code(SessionArgsError::ForceKey), "encryption") == 0);

    const dsd_session::Message bandwidth = error_message(SessionArgsError::AmBandwidth);
    check(message_text(message_source(bandwidth.id), bandwidth.args)
          == u"AM needs a bandwidth of 8 kHz or more: its 6 kHz channel does not fit a narrower one. Set the bandwidth "
             u"to 8, 12, 16, 24, 48 or 72 kHz, or choose another decode mode.");

    /* An argument that reads like a place for one stays as it is. */
    check(message_text("%2, %1%3 %", {u"%2", u"\u201cSite %1\u201d"}) == u"\u201cSite %1\u201d, %2%3 %");
    const std::vector<Text> ten{u"a", u"b", u"c", u"d", u"e", u"f", u"g", u"h", u"i", u"j"};
    check(message_text("%10 %1 %: %0 %%2", ten) == u"j a %: %0 %b");
}

} // namespace

int
main() {
    test_receivers();
    test_airspy();
    test_frequency_and_bandwidth();
    test_keys();
    test_radio_settings();
    test_messages();
    (void)std::printf("session plan rules hold\n");
    return 0;
}
