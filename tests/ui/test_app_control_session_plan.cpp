// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The session plan's field rules, option gates, sentences and starts, by fixed examples and without Qt.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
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
test_option_gates() {
    using dsd_session::extra_incomplete;
    using dsd_session::extra_safe;
    using dsd_session::recording_extra_error;
    using dsd_session::scan_extra_safe;
    using dsd_session::window_extra_error;
    check(extra_safe(u"-F -c5 -GFT.csv --bogus") && !extra_safe(u"-Fe") && !extra_safe(u"-\u00E9x"));
    check(extra_safe(u"-\u00E9") && !extra_safe(u"--show-keys=1") && !extra_safe(u"--trunk-scan-hold a"));
    check(scan_extra_safe(u"-F --scan-skip-silent-ms 500") && !scan_extra_safe(u"--scan-skip-silent"));
    check(!scan_extra_safe(u"-ft") && !scan_extra_safe(u"-FT"));

    /* An unknown long option and a word that is no option are skipped, an unknown short one ends the reading. */
    check(extra_incomplete(u"--") && extra_incomplete(u"-c --") && !extra_incomplete(u"--api-token --"));
    check(extra_incomplete(u"-Fc") && !extra_incomplete(u"-Fc5") && !extra_incomplete(u"-c 5"));
    check(extra_incomplete(u"--bogus -c") && extra_incomplete(u"x -c") && !extra_incomplete(u"-\u00E9 -c"));
    check(extra_incomplete(u"--if-hz -F") && !extra_incomplete(u"--config") && extra_incomplete(u"--api-token"));

    /* The options are named up to an unknown one, a long one included, or a "--". */
    const auto recording = [](const Text& options) { return recording_extra_error(options, true, true); };
    check(recording(u"x -7") == SessionArgsError::CallRecordingOption);
    check(recording(u"-c -7") == SessionArgsError::None && recording(u"--api-token -7") == SessionArgsError::None);
    check(recording(u"--bogus -7") == SessionArgsError::None && recording(u"-\u00E9 -7") == SessionArgsError::None);
    check(recording(u"-F -- -7") == SessionArgsError::None);
    check(recording(u"-- --wav-journal a") == SessionArgsError::None);
    check(recording(u"-7 --") == SessionArgsError::CallRecordingOption);
    check(recording(u"--wav-journal=a") == SessionArgsError::CallRecordingOption);
    check(recording(u"-Fw a") == SessionArgsError::CallRecordingStaticWav);
    check(recording(u"-P") == SessionArgsError::CallRecordingNoStorage);
    check(recording_extra_error(u"-w a -P", false, false) == SessionArgsError::None);
    check(window_extra_error(u"--frontend=gui") == SessionArgsError::WindowOption);
    check(window_extra_error(u"--frontends") == SessionArgsError::None);
    check(dsd_session::capture_extra_error(u"--iq-capture a") == SessionArgsError::IqCaptureOption);
    check(dsd_session::capture_extra_error(u"--iq-replay a") == SessionArgsError::None);
    check(dsd_session::extra_sets_pause_hold(u"--analog-record-max-gap-ms=500"));
    check(!dsd_session::extra_sets_preroll(u"\u00A0--analog-record-preroll-ms 500"));
    check(dsd_session::scan_extras(u" -F \t\u00A0 -c\xD800 ") == u"-F \u00A0 -c\uFFFD");
}

dsd_session::SystemInput
typed_system(const Text& decode_flag, const Text& extra_args) {
    dsd_session::SystemInput system;
    system.tuner.source = u"usb";
    system.decode_flag = given(decode_flag);
    system.extra_args = extra_args;
    return system;
}

void
test_receiver_options() {
    const auto conflict = [](const Text& decode_flag, const Text& extra_args, const Text& app_extra_args) {
        return dsd_session::receiver_option_conflict(typed_system(decode_flag, extra_args), u"airspy", app_extra_args);
    };
    check(conflict(u"-ft", u"-c 5", u"-F") == MessageId::None);
    check(conflict(u"-ft -i", u"", u"") == MessageId::ReceiverChosenDecode);
    check(conflict(u"", u"--airspy-serial=0", u"") == MessageId::ReceiverChosenExtras);
    check(conflict(u"", u"", u"--iq-replay a") == MessageId::ReceiverChosenAppExtras);
    check(conflict(u"", u"\u00A0", u"-i a") == MessageId::ReceiverChosenAppExtras);
    /* An option that begins in one field and ends in the next. */
    check(conflict(u"", u"-f", u"U") == MessageId::ReceiverChosenExtras);
    check(conflict(u"-f", u"U", u"") == MessageId::ReceiverChosenExtras);
    /* Only the three fields together have the -i, and U+FEFF is no input. */
    check(conflict(u"--rdio-api-key", u"--api-token -i", u"a.wav") == MessageId::ReceiverChosenExtras);
    check(conflict(u"--rdio-api-key", u"--api-token -i", u"\uFEFF") == MessageId::None);

    const auto error = [](const Text& decode_flag, const Text& extra_args, const Text& app_extra_args) {
        return dsd_session::app_receiver_options_error(typed_system(decode_flag, extra_args), app_extra_args);
    };
    check(error(u"-ft", u"-i a --config", u"-c 5") == SessionArgsError::None);
    check(error(u"-fU", u"", u"") == SessionArgsError::ReceiverOptionDecode);
    check(error(u"x", u"-r a", u"") == SessionArgsError::ReceiverArgsDecode);
    check(error(u"", u"-r a", u"") == SessionArgsError::ReceiverOptionExtras);
    check(error(u"", u"", u"-f B") == SessionArgsError::ReceiverOptionAppExtras);
    /* A stray word hides what follows it, unless the decoder has refused an unknown option before it. */
    check(error(u"", u"-F x", u"") == SessionArgsError::ReceiverArgsExtras);
    check(error(u"", u"--bogus x", u"") == SessionArgsError::None);
    check(error(u"", u"-\u00E9 x", u"") == SessionArgsError::None);
    check(error(u"", u"", u"-i -- x") == SessionArgsError::ReceiverArgsAppExtras);
    /* A blank word is trimmed from the end of the options, not from between the two fields. */
    check(error(u"", u"-F \u00A0", u"") == SessionArgsError::None);
    check(error(u"", u"-F \u00A0", u"-F") == SessionArgsError::ReceiverArgsExtras);
}

void
test_capture_route() {
    using dsd_session::capture_route_error;
    dsd_session::SystemInput system = typed_system(u"-fs", u" ");
    check(capture_route_error(system, u"\u00A0") == MessageId::None);
    check(capture_route_error(system, u"-F") == MessageId::CaptureAppExtras);
    system.decode_flag.text = u"-fs ";
    check(capture_route_error(system, u"") == MessageId::CaptureDecodeMode);
    system.extra_args = u"-F";
    check(capture_route_error(system, u"-F") == MessageId::CaptureExtras);
    system.tuner.source = u"file";
    check(capture_route_error(system, u"") == MessageId::CaptureNeedsRadio);
    check(dsd_session::capture_decode_flags().size() == 13);
}

void
test_decode_flag_bandwidth() {
    using dsd_session::effective_bandwidth_khz;
    using dsd_session::tetra_rate_error;
    check(effective_bandwidth_khz(u"-f T", u"usb", 0, 24) == 72);
    check(effective_bandwidth_khz(u"-fT", u"usb", 48, 24) == 48);
    check(effective_bandwidth_khz(u"-fT -fs", u"usb", -1, 24) == 24);
    check(tetra_rate_error(u"-fT", u"usb", 48, 72) == SessionArgsError::TetraRate);
    check(tetra_rate_error(u"-fT", u"usb", 0, 48) == SessionArgsError::None);
    check(tetra_rate_error(u"-fs", u"usb", 48, 48) == SessionArgsError::None);
    check(dsd_session::am_bandwidth_error(u"usb", 0, 6) == SessionArgsError::AmBandwidth);
    check(dsd_session::am_bandwidth_error(u"usb", 12, 6) == SessionArgsError::None);
}

using Args = std::vector<Text>;

/* Whether @p system starts with @p args, checked and unchecked, and no fault is told of. */
bool
starts_as(const dsd_session::SystemInput& system, dsd_session::StartPrefs prefs, const Args& args) {
    for (const bool checked : {true, false}) {
        prefs.check_structure = checked;
        const dsd_session::StartArgs start = dsd_session::build_start(system, prefs);
        if (start.refusal.error != SessionArgsError::None || start.args != args
            || start.fault.field != dsd_session::SessionArgsField::None || !start.fault.detail.empty()) {
            return false;
        }
    }
    return true;
}

void
test_starts() {
    dsd_session::SystemInput system = typed_system(u"-ft", u"-c 5");
    system.tuner.rtl_serial = u"1090";
    system.tuner.freq_mhz = u" 155.5 ";
    system.tuner.ppm = u"+5";
    system.trunking = true;
    system.hangtime = u"2.25";
    system.channel_csv = u"chan map.csv";
    system.group_csv = u"-group.csv";
    system.key_type = u"hex";
    system.key_value = u"0x12 34-56:78 9a";
    system.radio.given = true;
    system.radio.is_map = true;
    system.radio.squelch = given(u"auto+5");
    system.dmr_overrides_path = u"channels.csv";
    dsd_session::StartPrefs prefs;
    prefs.extra_args = u"--frame-log a.log";
    prefs.recording_folder = u"/calls";
    check(starts_as(system, prefs,
                    {u"--frontend",
                     u"none",
                     u"-i",
                     u"rtl:serial=1090:155.5M:30:5:48:0:2",
                     u"--squelch-analog-default",
                     u"noise+10",
                     u"-o",
                     u"pulse",
                     u"-C",
                     u"chan map.csv",
                     u"-G",
                     u"./-group.csv",
                     u"-H",
                     u"123456789A",
                     u"-ft",
                     u"-T",
                     u"--tg-lockout-persist",
                     u"--enc-lockout",
                     u"-t",
                     u"2.3",
                     u"-7",
                     u"/calls",
                     u"--wav-journal",
                     u"/calls/recordings.jsonl",
                     u"-c",
                     u"5",
                     u"--frame-log",
                     u"a.log",
                     u"--squelch",
                     u"auto+5",
                     u"--dmr-chan-overrides",
                     u"channels.csv"}));

    /* The app receiver comes last, with every setting of its own. */
    system = typed_system(u"", u"-i a.wav");
    system.tuner.freq_mhz = u"155.5";
    prefs = dsd_session::StartPrefs();
    prefs.squelch_default = u"off";
    prefs.app_receiver.kind = u"airspy";
    prefs.app_receiver.airspy.settings[1] = given(u"Auto");
    prefs.app_receiver.airspy.settings[2] = given(u"Linearity");
    check(starts_as(system, prefs,
                    {u"--frontend",
                     u"none",
                     u"-o",
                     u"pulse",
                     u"--tg-lockout-persist",
                     u"--enc-lockout",
                     u"-t",
                     u"2.0",
                     u"-i",
                     u"a.wav",
                     u"-i",
                     u"airspy:155.5M:48:0:2",
                     u"--airspy-serial=",
                     u"--airspy-sample-rate",
                     u"0",
                     u"--airspy-gain-mode",
                     u"linearity",
                     u"--airspy-sensitivity-gain",
                     dsd_session::airspy_defaults().settings[3].text,
                     u"--airspy-linearity-gain",
                     dsd_session::airspy_defaults().settings[4].text,
                     u"--airspy-lna-gain",
                     dsd_session::airspy_defaults().settings[5].text,
                     u"--airspy-mixer-gain",
                     dsd_session::airspy_defaults().settings[6].text,
                     u"--airspy-vga-gain",
                     dsd_session::airspy_defaults().settings[7].text,
                     u"--airspy-lna-agc",
                     dsd_session::airspy_defaults().settings[8].text,
                     u"--airspy-mixer-agc",
                     dsd_session::airspy_defaults().settings[9].text,
                     u"--airspy-bias-tee",
                     u"0"}));

    system = typed_system(u"", u"");
    system.tuner.source = u"udp";
    system.tuner.port = {true, 7355};
    prefs.app_receiver = dsd_session::AppReceiver();
    check(starts_as(system, prefs,
                    {u"--frontend", u"none", u"-i", u"udp:0.0.0.0:7355", u"-o", u"pulse", u"--tg-lockout-persist",
                     u"--enc-lockout", u"-t", u"2.0"}));
}

void
test_refusals() {
    using dsd_session::build_start;
    using dsd_session::preflight;
    using dsd_session::refusal_owner;
    dsd_session::StartPrefs prefs;
    dsd_session::SystemInput system = typed_system(u"-ft", u"--show-keys");
    system.name = u"Site %1";
    system.tuner.source = u"airspy";
    system.tuner.freq_mhz = u"10";
    system.hangtime = u"31";
    check(build_start(system, prefs).refusal.error == SessionArgsError::UnsafeOption);
    check(std::strcmp(refusal_owner(SessionArgsError::UnsafeOption, system, prefs), "item") == 0);
    system.extra_args.clear();
    const dsd_session::Refusal range = preflight(system, prefs);
    check(range.error == SessionArgsError::AirspyFrequency && range.message.id == MessageId::AirspyRange);
    check(range.message.args == Args{u"\u201cSite %1\u201d at 10 MHz"});
    system.tuner.freq_mhz = u"155.5";
    check(preflight(system, prefs).error == SessionArgsError::None);
    check(build_start(system, prefs).refusal.error == SessionArgsError::Hangtime);
    check(dsd_session::saved_row_error(system, prefs).id == MessageId::Hangtime);

    /* The place of an argument is counted in its field, and a row that is saved is not checked for it. */
    system.hangtime.clear();
    prefs.extra_args = u"-F --profile night";
    dsd_session::StartArgs start = build_start(system, prefs);
    check(start.args.empty() && start.refusal.error == SessionArgsError::ExtraStructure);
    check(start.fault.field == dsd_session::SessionArgsField::AppExtras);
    check(start.fault.detail.compare(0, 23, u"--profile (argument 2):") == 0);
    check(std::strcmp(refusal_owner(start.refusal.error, system, prefs), "appExtras") == 0);
    check(dsd_session::saved_row_error(system, prefs).id == MessageId::None);
    prefs.config_path = "a.ini";
    check(build_start(system, prefs).refusal.error == SessionArgsError::None);
    check(!dsd_session::argv_sound({u"--profile", u"night"}, "") && dsd_session::argv_sound({u"-F"}, ""));
    check(!dsd_session::argv_sound({Text(u"-F\0", 3)}, ""));
    system.profile.vendor_args = {u"-9", u"99999"};
    start = build_start(system, prefs);
    check(start.refusal.error == SessionArgsError::ProfileArguments);
    check(start.fault.field == dsd_session::SessionArgsField::None && start.fault.detail.empty());

    /* The receiver's fault is the app's once the app receiver is in the system. */
    system = typed_system(u"-ft", u"");
    system.tuner.freq_mhz = u"155.5";
    prefs = dsd_session::StartPrefs();
    prefs.app_receiver.kind = u"rtltcp";
    prefs.app_receiver.host = u"a b";
    check(build_start(system, prefs).refusal.error == SessionArgsError::Endpoint);
    check(dsd_session::apply_app_receiver(&system.tuner, prefs.app_receiver));
    for (const SessionArgsError error : {SessionArgsError::Endpoint, SessionArgsError::RtlSerial,
                                         SessionArgsError::AirspySerial, SessionArgsError::AirspySettings}) {
        check(std::strcmp(refusal_owner(error, system, prefs), "receiver") == 0);
    }

    dsd_session::ArgvFault fault;
    fault.field = dsd_session::SessionArgsField::AppExtras;
    check(dsd_session::structure_advice(fault, false) == MessageId::TapRetry);
    check(dsd_session::structure_advice(fault, true) == MessageId::ClickRetry);
    fault = {dsd_session::SessionArgsField::Item, u"-G is empty"};
    const dsd_session::Message refused = dsd_session::structure_message(fault, u"");
    check(dsd_session::message_text(dsd_session::message_source(refused.id), refused.args)
          == u"This source has settings the decoder refuses: -G is empty.");
}

void
test_opened_receivers() {
    dsd_session::SystemInput system;
    system.tuner.source = u"tcp";
    system.tuner.host = u" 192.0.2.1 ";
    system.tuner.port.number = 7355;
    system.tuner.rtl_serial = u"A1";
    system.file_path = u"a.wav";
    dsd_session::OpenedReceiver opened = dsd_session::opened_receiver(system);
    check(opened.host == u"192.0.2.1" && opened.port == 7355 && opened.serial.empty() && !opened.file_path.present);

    dsd_session::AppReceiver receiver;
    receiver.kind = u"rtltcp";
    receiver.host = u"192.0.2.2";
    check(!dsd_session::apply_app_receiver(&system.tuner, receiver));
    system.tuner.source = u"usb";
    check(dsd_session::apply_app_receiver(&system.tuner, receiver));
    check(!dsd_session::apply_app_receiver(&system.tuner, receiver));
    opened = dsd_session::opened_receiver(system);
    check(opened.source == u"rtltcp" && opened.host == u"192.0.2.2" && opened.port == 1234 && opened.serial.empty());

    check(dsd_session::dmr_channels_csv({}).empty());
    check(dsd_session::dmr_channels_csv({{3, 0}, {40, 4294967295}}) == "lpcn,frequency_hz\n3,0\n40,4294967295\n");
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
    test_option_gates();
    test_receiver_options();
    test_capture_route();
    test_decode_flag_bandwidth();
    test_starts();
    test_refusals();
    test_opened_receivers();
    test_messages();
    (void)std::printf("session plan rules hold\n");
    return 0;
}
