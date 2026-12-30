// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the session plan makes of single fields and of one field of options, a row each.
 */

#include "test_app_control_session_plan_rules.h"

#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <string>
#include <vector>

namespace {

namespace plan = dsd_session;
using dsd_session::MessageId;
using dsd_session::SessionArgsError;
using dsd_session::Text;

int g_failures = 0;

/* @p text in ASCII, any other character as its number. */
std::string
printable(const Text& text) {
    std::string out;
    for (const char16_t unit : text) {
        char escaped[8] = {};
        (void)DSD_SNPRINTF(escaped, sizeof escaped, unit >= 0x20 && unit < 0x7F ? "%c" : "<%04x>",
                           static_cast<unsigned>(unit));
        out += escaped;
    }
    return out;
}

void
expect_text(const char* table, const Text& input, const std::string& actual, const std::string& expected) {
    if (actual != expected) {
        DSD_FPRINTF(stderr, "FAIL: %s '%s' gives '%s', not '%s'\n", table, printable(input).c_str(), actual.c_str(),
                    expected.c_str());
        ++g_failures;
    }
}

/* ---- Options ---- */

/* What there is to say of one field of options, a letter each:
   u  unsafe, else  n  not for a scan          i  incomplete
   r  takes the recordings' place              w  a -w while calls are recorded     p  a -P without storage
   d  a desktop window's to decide             c  the I/Q capture's                 g, l  sets the pause, the pre-roll
   I  an input that no app receiver replaces, else  H  hides what follows           v  chooses the receiver
   s  chooses it by an Airspy's serial alone */
std::string
found_in(const Text& options) {
    dsd_session::SystemInput system;
    system.extra_args = options;
    const SessionArgsError receiver = plan::app_receiver_options_error(system, u"");
    const bool chosen = plan::receiver_option_conflict(system, u"usb", u"") != MessageId::None;

    const struct {
        char letter;
        bool found;
    } facts[] = {
        {'u', !plan::extra_safe(options)},
        {'n', plan::extra_safe(options) && !plan::scan_extra_safe(options)},
        {'i', plan::extra_incomplete(options)},
        {'r', plan::recording_extra_error(options, false, false) == SessionArgsError::CallRecordingOption},
        {'w', plan::recording_extra_error(options, true, false) == SessionArgsError::CallRecordingStaticWav},
        {'p', plan::recording_extra_error(options, false, true) == SessionArgsError::CallRecordingNoStorage},
        {'d', plan::window_extra_error(options) == SessionArgsError::WindowOption},
        {'c', plan::capture_extra_error(options) == SessionArgsError::IqCaptureOption},
        {'g', plan::extra_sets_pause_hold(options)},
        {'l', plan::extra_sets_preroll(options)},
        {'I', receiver == SessionArgsError::ReceiverOptionExtras},
        {'H', receiver == SessionArgsError::ReceiverArgsExtras},
        {'v', chosen},
        {'s', !chosen && plan::receiver_option_conflict(system, u"airspy", u"") != MessageId::None},
    };

    std::string letters;
    for (const auto& fact : facts) {
        letters += fact.found ? std::string(1, fact.letter) : std::string();
    }
    return letters;
}

void
test_options() {
    static const struct {
        const char16_t* options;
        const char* found;
    } kRows[] = {
        {u"", ""},
        {u" ", ""},
        {u"-F -c5 -GFT.csv", ""},
        /* Where the reading ends: at a "--" that is no value, at an unknown option, not at a word that is none. */
        {u"--bogus -i", "niH"},
        {u"--bogus x", ""},
        {u"-i -- x", "niHv"},
        {u"-i -- -7", "nirHv"},
        {u"-- -7", "iH"},
        {u"-7 --", "irH"},
        {u"-F -- -7", "iH"},
        {u"--api-token -- -7", "irdH"},
        {u"--api-token --", "d"},
        {u"-c -- -7", "irH"},
        {u"--wav-journal -- -7", "irH"},
        {u"--config -- -7", "idH"},
        {u"--config --", "idH"},
        {u"--config -7", "irdH"},
        {u"--config a -7", "irdH"},
        {u"--if-hz -7", "irH"},
        {u"--if-hz 1 -7", "irH"},
        {u"--if-hz", "iH"},
        {u"x -7", "irH"},
        {u"- -7", "irH"},
        {u"--bogus -7", "iH"},
        {u"--opt=value -7", "iH"},
        {u"-\u00E9 -7", ""},
        {u"-: -7", ""},
        {u"-F: -7", "u"},
        {u"-, -7", ""},
        {u"--squelch=-7 -7", "irH"},
        {u"--squelch -7", ""},
        /* A value in the next word, attached to its option or to a group of them, or missing. */
        {u"-c -7", ""},
        {u"-c5 -7", "irH"},
        {u"-Fw a", "uw"},
        {u"-FeP", "up"},
        {u"-FcP -7", "uirH"},
        {u"-Fc", "uiH"},
        {u"-Fc5", "u"},
        {u"x -c", "iH"},
        {u"--bogus -c", "iH"},
        {u"-\u00E9 -c", ""},
        {u"-c --api-token x", "idH"},
        /* Only white space of ASCII parts two words, and U+FEFF is no input. */
        {u"\t-7\n\v\f\r-P", "r"},
        {u"\u00A0-7", "H"},
        {u"-7\u00A0", "rH"},
        {u"-i \uFEFF", "nv"},
        /* Half of a surrogate pair hides no option. */
        {u"-7 \xD800", "r"},
        {u"-\xD800 -7", "u"},
        {u"-i \xDC00", "nv"},
        {u"--api-token \xD800 -r a", "Iv"},
        /* Inputs, and the decode modes that are some. */
        {u"-i a.wav", "nv"},
        {u"-r a", "Iv"},
        {u"-fU", "nIv"},
        {u"-f U", "nIv"},
        {u"-fBx", "nIv"},
        {u"-fP", "nIv"},
        {u"-fs", "n"},
        {u"-f", "niH"},
        {u"-mq", "n"},
        {u"-C a", "n"},
        {u"-Y", "n"},
        {u"-T", "n"},
        {u"-N", "d"},
        {u"-o null", "d"},
        {u"-h", "d"},
        {u"-O", "d"},
        /* Each long option that is somebody's, and names that only begin or end like one. */
        {u"--show-keys", "u"},
        {u"--show-keys=1", "u"},
        {u"--SHOW-KEYS", ""},
        {u"--trunk-scan-hold a", "u"},
        {u"--trunk-scan=a", "n"},
        {u"--p25-bandplan a", "n"},
        {u"--iq-replay a", "nIv"},
        {u"--iq-replay=a", "nIv"},
        {u"--iq-replay-rate realtime", "n"},
        {u"--scan-voice-only", "n"},
        {u"--no-scan-voice-only", "n"},
        {u"--scan-skip-silent", "n"},
        {u"--no-scan-skip-silent", "n"},
        {u"--scan-skip-silent-ms 500", ""},
        {u"--scan-skip-silent-ms=500", ""},
        {u"--wav-journal=a", "r"},
        {u"--wav-journals", ""},
        {u"--rdio-api-delete-after-upload", "r"},
        {u"--frontend=gui", "d"},
        {u"--config", "d"},
        {u"--no-config", "d"},
        {u"--profile a", "d"},
        {u"--strict-config", "d"},
        {u"--print-config", "d"},
        {u"--validate-config", "d"},
        {u"--dump-config-template", "d"},
        {u"--list-profiles", "d"},
        {u"--interactive-setup", "d"},
        {u"--iq-info a", "d"},
        {u"--rtl-list", "d"},
        {u"--airspy-list", "d"},
        {u"--calc-lcn a", "d"},
        {u"--api", "idH"},
        {u"--api-bind a", "d"},
        {u"--api-token a", "d"},
        {u"--api-token-file a", "d"},
        {u"--apis", ""},
        {u"--iq-capture a", "c"},
        {u"--iq-capture-format=a", "c"},
        {u"--iq-capture-max-mb 5", "c"},
        {u"--iq-capture-rate 5", ""},
        {u"--analog-record-max-gap-ms 500", "g"},
        {u"--analog-record-preroll-ms=500", "l"},
        {u"-c --analog-record-max-gap-ms", "igH"},
        {u"--airspy-serial=0", "s"},
        {u"--airspy-serial 0 -7", "irHs"},
    };

    for (const auto& row : kRows) {
        expect_text("options", row.options, found_in(row.options), row.found);
    }
    /* A NUL ends what the decoder reads of a word, and is no option's letter. */
    const Text nul(1, u'\0');
    expect_text("options with NUL", u"-", found_in(u"-" + nul + u" -7"), "");
    expect_text("options with NUL", u"--api", found_in(u"--api" + nul + u"x -7"), "");
}

/* ---- More fields of options than a table can show ---- */

/* The FNV-1a hash of what is added. It is held to the one that the answers had when the rules above were last changed on
   purpose. */
class Checksum {
  public:
    void
    add(const std::string& answer) {
        for (const char c : answer + '\n') {
            m_hash = (m_hash ^ static_cast<unsigned char>(c)) * 0x100000001B3U;
        }
    }

    std::string
    hex() const {
        char text[17] = {};
        (void)DSD_SNPRINTF(text, sizeof text, "%016llx", static_cast<unsigned long long>(m_hash));
        return text;
    }

  private:
    std::uint64_t m_hash = 0xCBF29CE484222325U;
};

void
test_many_options() {
    static const char16_t* const kWords[] = {u"-i",
                                             u"-ia.wav",
                                             u"-i\uFEFF",
                                             u"-f",
                                             u"-fU",
                                             u"-fBx",
                                             u"-fs",
                                             u"-c",
                                             u"-c5",
                                             u"-F",
                                             u"-Fe",
                                             u"-Fi",
                                             u"-FfP",
                                             u"-F\u00E9",
                                             u"-\u00E9",
                                             u"-\u00E9F",
                                             u"-:",
                                             u"-r",
                                             u"-w",
                                             u"-P",
                                             u"-7",
                                             u"-7calls",
                                             u"-N",
                                             u"-T",
                                             u"-",
                                             u"--",
                                             u"---",
                                             u"x",
                                             u"U",
                                             u"\uFEFF",
                                             u"\u00A0",
                                             u"\u00A0-F",
                                             u"--bogus",
                                             u"--bogus=1",
                                             u"--api-token",
                                             u"--api-token=-7",
                                             u"--config",
                                             u"--if-hz",
                                             u"--iq-replay",
                                             u"--enc-lockout",
                                             u"--squelch",
                                             u"--squelch=off",
                                             u"--airspy-serial",
                                             u"--airspy-serial=1",
                                             u"--analog-record-max-gap-ms",
                                             u"--iq-capture=a",
                                             u"\xD800"};
    Checksum pairs;
    for (const char16_t* first : kWords) {
        for (const char16_t* second : kWords) {
            pairs.add(found_in(Text(first) + u' ' + second));
        }
    }
    expect_text("every two words", u"", pairs.hex(), "0c62ef3207dc8790");

    /* What one field ends with and the next begins with. */
    static const char16_t* const kEnds[] = {u"",        u"-i",          u"-f", u"-c", u"-F",     u"--",
                                            u"--bogus", u"--api-token", u"x",  u"U",  u"\u00A0", u"-r"};
    Checksum fields;
    for (const char16_t* flag : kEnds) {
        for (const char16_t* extras : kEnds) {
            for (const char16_t* app : kEnds) {
                dsd_session::SystemInput system;
                system.decode_flag.present = true;
                system.decode_flag.text = flag;
                system.extra_args = extras;
                std::string answer = dsd_session::error_code(plan::app_receiver_options_error(system, app));
                for (const char16_t* kind : {u"usb", u"airspy"}) {
                    answer += '|';
                    answer += dsd_session::message_source(plan::receiver_option_conflict(system, kind, app));
                }
                fields.add(answer);
            }
        }
    }
    expect_text("every three fields", u"", fields.hex(), "689fc9b60a3f48e5");
}

/* ---- Keys and profiles ---- */

/* @p value as the decoder gets it, or "-" for no key of @p type. */
std::string
key_text(const Text& type, const Text& value) {
    return plan::key_valid(type, value) ? printable(plan::key_value_normalize(type, value)) : "-";
}

void
test_keys() {
    static const struct {
        const char16_t* type;
        const char16_t* value;
        const char* written;
    } kRows[] = {
        {u"", u"", ""},
        {u"", u"0", "-"},
        {u"aes", u"12", "-"},
        {u"Hex", u"1234567890", "-"},
        {u"basic", u" 255 ", "255"},
        {u"basic", u"256", "-"},
        {u"basic", u"", "-"},
        {u"basic", u"007", "007"},
        {u"basic", u"-5", "-"},
        {u"basic", u"1 2", "-"},
        {u"basic", u"\u0661", "-"},
        {u"basic", u"4294967296", "-"},
        {u"scrambler", u"\u00A032767\n", "32767"},
        {u"scrambler", u"32768", "-"},
        {u"hex", u"0x12-34:56 78 9a", "123456789A"},
        {u"hex", u"0X0x12345678", "-"},
        {u"hex", u"12345678\uFB00", "12345678FF"},
        {u"hex", u"123456789\uFB03", "-"},
        {u"hex", u"123456789g", "-"},
        {u"hex", u"123456789", "-"},
        {u"hex", u"0123456789abcdef0123456789abcdef", "0123456789ABCDEF0123456789ABCDEF"},
        {u"hex", u"0123456789abcdef0123456789abcdef0123456789abcdef", "-"},
        {u"hex", u"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
         "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF"},
        {u"rc4", u"0", "0"},
        {u"rc4", u"0x", "-"},
        {u"rc4", u"0123456789abcdef", "0123456789ABCDEF"},
        {u"rc4", u"0123456789abcdef0", "-"},
        {u"m17Scrambler", u"a1", "A1"},
        {u"m17Scrambler", u"0001", "0001"},
        {u"m17Scrambler", u"0a0b0c", "0A0B0C"},
        {u"m17Scrambler", u"0a0b0", "-"},
        {u"m17Scrambler", u"000000", "-"},
        {u"m17Aes", u"0123456789abcdef0123456789abcdef", "0123456789ABCDEF0123456789ABCDEF"},
        {u"m17Aes", u"0123456789abcdef0123456789abcdef0123456789abcdef",
         "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF"},
        {u"m17Aes", u"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
         "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF"},
        {u"m17Aes", u"0123456789abcdef", "-"},
        {u"m17Aes", u"00000000000000000000000000000000", "-"},
    };

    for (const auto& row : kRows) {
        expect_text("key", Text(row.type) + u' ' + row.value, key_text(row.type, row.value), row.written);
    }

    /* A protocol's own widths, whatever else the key is: '1' refuses for P25, '2' for NXDN. */
    static const struct {
        const char16_t* value;
        const char* refused;
    } kWidths[] = {
        {u"", ""},
        {u"1234567890", "12"},
        {u"0x12345678\uFB00", "12"},
        {u"123456789", "2"},
        {u"0123456789abcdef0123456789abcdef", "2"},
        {u"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", ""},
    };

    for (const auto& row : kWidths) {
        const std::string refused =
            std::string(plan::key_protocol_error(u"p25", u"hex", row.value) == MessageId::KeyP25Aes ? "1" : "")
            + (plan::key_protocol_error(u"nxdn", u"hex", row.value) == MessageId::KeyNxdnAes ? "2" : "");
        expect_text("key width", row.value, refused, row.refused);
        expect_text("key width of another type", row.value,
                    plan::key_protocol_error(u"p25", u"rc4", row.value) == MessageId::None
                            && plan::key_protocol_error(u"dmr", u"hex", row.value) == MessageId::None
                        ? ""
                        : "refused",
                    "");
    }
}

void
test_profiles_and_flags() {
    /* The decode mode a flag selects, and which of the protocols' profiles go with it. */
    static const struct {
        const char16_t* flag;
        const char* expected;
    } kRows[] = {
        {u"", "1 p25 dmr nxdn m17 dstar ysf"},
        {u"-ft", "13 p25"},
        {u"-f1", "2 p25"},
        {u"-f2", "3 p25"},
        {u"-mq", "-1 p25"},
        {u"-fs", "4 dmr"},
        {u"-fi", "5 nxdn"},
        {u"-fn", "6 nxdn"},
        {u"-fz", "12 m17"},
        {u"-fd", "9 dstar"},
        {u"-fy", "8 ysf"},
        {u"-fm", "11 p25 dmr nxdn m17 dstar ysf"},
        {u"-fp", "-1 p25 dmr nxdn m17 dstar ysf"},
        {u"-fT", "17 p25 dmr nxdn m17 dstar ysf"},
        {u"-fM", "16 p25 dmr nxdn m17 dstar ysf"},
        {u"-fA", "14 p25 dmr nxdn m17 dstar ysf"},
        {u"-fa", "1 p25 dmr nxdn m17 dstar ysf"},
        {u"-fx", "7 p25 dmr nxdn m17 dstar ysf"},
        {u"-f", "-1 p25 dmr nxdn m17 dstar ysf"},
        {u"fs", "-1 p25 dmr nxdn m17 dstar ysf"},
        {u"-F1", "-1 p25 dmr nxdn m17 dstar ysf"},
        {u"   ", "1 p25 dmr nxdn m17 dstar ysf"},
        {u"-mq -f1 ", "2 p25"},
        {u"-fs\t-ft", "-1 p25"},
        {u"-f\u0173", "-1 p25 dmr nxdn m17 dstar ysf"},
        {u"\u00A0", "1 p25 dmr nxdn m17 dstar ysf"},
        {u"-fss", "-1 dmr"},
    };

    for (const auto& row : kRows) {
        dsd_session::SystemInput system;
        system.decode_flag.present = true;
        system.decode_flag.text = row.flag;
        std::string found = std::to_string(plan::decode_mode_for_flag(row.flag));
        for (const char* protocol : {"p25", "dmr", "nxdn", "m17", "dstar", "ysf"}) {
            system.profile.protocol = Text(protocol, protocol + std::char_traits<char>::length(protocol));
            found += plan::profile_compatible(system) ? std::string(1, ' ') + protocol : std::string();
        }
        expect_text("flag", row.flag, found, row.expected);
        for (const char16_t* any : {u"", u"mixed"}) {
            system.profile.protocol = any;
            expect_text("flag with any profile", row.flag, plan::profile_compatible(system) ? "" : "refused", "");
        }
        system.profile.protocol = u"P25";
        system.profile.legacy = true;
        expect_text("flag with an old profile", row.flag, plan::profile_compatible(system) ? "" : "refused", "");
    }
}

/* ---- Squelch, frequency, bandwidth ---- */

void
test_squelches() {
    /* 'd' for the app's default, 's' for a squelch. */
    static const struct {
        const char16_t* setting;
        const char* taken;
    } kRows[] = {
        {u"", ""},          {u"off", "ds"},      {u"OFF", "s"},      {u"0", "s"},         {u"-60", "s"},
        {u"-60.5", "s"},    {u"0.001", "s"},     {u"auto", "s"},     {u"auto+2", ""},     {u"auto+3", "ds"},
        {u"auto+30", "ds"}, {u"auto+31", ""},    {u"auto+03", "s"},  {u"auto+300", ""},   {u"auto+99999999999", ""},
        {u"noise", "s"},    {u"noise+10", "ds"}, {u"noise+10 ", ""}, {u" off", ""},       {u"noise++5", ""},
        {u"auto+", ""},     {u"auto-5", ""},     {u"Auto+5", "s"},   {u"auto+10\n", "s"}, {u"off\n", "s"},
        {u"off\n\n", ""},   {u"\n", ""},         {u"-60 dB", ""},    {u"1e-3", "s"},      {u"1e400", ""},
        {u"+", ""},         {u"xauto+5", ""},    {u"auto+5+5", ""},  {u"noise+5a", ""},   {u"other+5", ""},
    };

    for (const auto& row : kRows) {
        const std::string taken = std::string(plan::squelch_default_valid(row.setting) ? "d" : "")
                                  + (plan::squelch_valid(row.setting) ? "s" : "");
        expect_text("squelch", row.setting, taken, row.taken);
    }
}

void
test_frequencies() {
    static const struct {
        const char16_t* mhz;
        const char* hz;
    } kRows[] = {
        {u"", "0"},
        {u"0", "0"},
        {u"-1", "0"},
        {u" +155.500 ", "155500000"},
        {u"1.555e2", "155500000"},
        {u"155.5M", "0"},
        {u"155,5", "0"},
        {u"0x9b", "0"},
        {u"inf", "0"},
        {u"1e400", "0"},
        {u"1e-400", "0"},
        {u"0.0000004", "0"},
        {u"0.0000005", "1"},
        {u"4294.967295", "4294967295"},
        {u"4294.967296", "0"},
        {u".5", "500000"},
        {u"5.", "5000000"},
        {u"155.50000049", "155500000"},
        {u"155.50000050", "155500001"},
        {u"\u00A0155.5\u3000", "155500000"},
        {u"155.5 6", "0"},
    };

    for (const auto& row : kRows) {
        expect_text("frequency", row.mhz, std::to_string(plan::freq_hz(row.mhz)), row.hz);
    }
}

void
test_bandwidths() {
    /* The bandwidth a source runs at when asked for one, 'a' where AM fits and 't' where TETRA decodes. */
    static const struct {
        const char16_t* source;
        int khz;
        const char* runs;
    } kRows[] = {
        {u"usb", 0, "48a"},      {u"usb", 4, "4"},        {u"usb", 6, "6"},       {u"usb", 8, "8a"},
        {u"usb", 36, "48a"},     {u"usb", 72, "72at"},    {u"usb", 100, "48a"},   {u"airspy", -1, "48a"},
        {u"airspy", 1, "4"},     {u"airspy", 7, "6"},     {u"airspy", 25, "24a"}, {u"airspy", 60, "48a"},
        {u"airspy", 61, "72at"}, {u"airspy", 72, "72at"}, {u"airspy", 73, "48a"}, {u"rtltcp", 25, "48a"},
        {u"rtltcp", 72, "72at"}, {u"udp", 6, "6at"},      {u"file", -2, "-2at"},  {u"Airspy", 25, "25at"},
    };

    for (const auto& row : kRows) {
        const std::string runs = std::to_string(plan::dsp_bandwidth_khz(row.source, row.khz))
                                 + (plan::am_fits_bandwidth(row.source, row.khz) ? "a" : "")
                                 + (plan::tetra_runs_on(row.source, row.khz) ? "t" : "");
        expect_text("bandwidth", Text(row.source) + u' ' + Text(1, static_cast<char16_t>(u'0' + row.khz % 10)), runs,
                    row.runs);
    }
    Text why = u"before";
    expect_text("width", u"25 kHz on 4",
                plan::analog_width_fits(u"usb", 4, DSD_ANALOG_DEMOD_FM, 25000, &why) ? "fits" : printable(why),
                "NFM bandwidth 25 kHz does not fit the 4 kHz DSP rate (the largest width it fits is 2.4 kHz); set the "
                "RTL DSP bandwidth to 48 or 72 kHz");
    why = u"before";
    expect_text("width", u"12.5 kHz on 48",
                plan::analog_width_fits(u"usb", 48, DSD_ANALOG_DEMOD_FM, 12500, &why) ? "fits " + printable(why) : "",
                "fits before");
}

/* ---- Receivers and files ---- */

void
test_receivers() {
    static const struct {
        const char16_t* key;
        const char16_t* value;
        const char* written;
    } kSettings[] = {
        {u"sample_rate", u" AUTO ", "0"}, {u"sample_rate", u"2500000", "2500000"},
        {u"lna_gain", u"auto", "auto"},   {u"gain_mode", u" Linearity", "linearity"},
        {u"gain_mode", u"07", "07"},      {u"bias_tee", u"On", "1"},
        {u"lna_agc", u"true", "1"},       {u"mixer_agc", u"YES", "1"},
        {u"bias_tee", u"off", "0"},       {u"lna_agc", u"False", "0"},
        {u"mixer_agc", u"no", "0"},       {u"mixer_agc", u" +07 ", "7"},
        {u"vga_gain", u"on", "on"},       {u"vga_gain", u" -3", "-3"},
        {u"vga_gain", u" 5.0 ", " 5.0 "}, {u"serial", u"9223372036854775808", "9223372036854775808"},
    };

    for (const auto& row : kSettings) {
        expect_text("Airspy setting", Text(row.key) + u'=' + row.value,
                    printable(plan::airspy_value(row.key, row.value)), row.written);
    }

    static const struct {
        const char16_t* source;
        const char* identity;
    } kIdentities[] = {{u"usb", "usb|a1B2"},
                       {u"airspy", "airspy|0123456789ABCDEF"},
                       {u"rtltcp", "rtltcp|radio.example:1234"},
                       {u"tcp", "tcp|radio.example:1234"},
                       {u"udp", "udp|1234"},
                       {u"file", "file|/c/a.wav"},
                       {u"soapy", "soapy"}};

    for (const auto& row : kIdentities) {
        dsd_session::TunerInput tuner;
        tuner.source = row.source;
        tuner.host = u" Radio.Example ";
        tuner.port.number = 1234;
        tuner.rtl_serial = u"a1B2";
        tuner.airspy.settings[0].present = true;
        tuner.airspy.settings[0].text = u"0123456789abcdef";
        expect_text("identity", row.source, printable(plan::receiver_identity(tuner, u"/c/a.wav")), row.identity);
    }

    static const struct {
        const char16_t* path;
        const char* capture;
    } kFiles[] = {{u"", ""},
                  {u".iq", "capture"},
                  {u"a.IQ", "capture"},
                  {u"a.Iq.JSON", "capture"},
                  {u"a.iq.j\u017Fon", "capture"},
                  {u"a.json", ""},
                  {u"a.iq/", ""},
                  {u"a.iq/b.wav", ""},
                  {u"a.iq\\b.wav", ""},
                  {u"x\\a.iq", "capture"},
                  {u"x/y\\a.iq.json", "capture"},
                  {u"a.iq ", ""},
                  {u"a.iqx", ""},
                  {u"iq", ""},
                  {u"a.\u0131q", ""}};

    for (const auto& row : kFiles) {
        expect_text("file", row.path, plan::iq_capture_name(row.path) ? "capture" : "", row.capture);
    }
}

/* Settings confirmed on the air: what they add, or "-" for those that no start takes. @p number: how the modulation
   reads as a number, which is what is written. */
void
test_radio_settings() {
    static const struct {
        const char16_t* flag;
        const char16_t* modulation;
        int number;
        const char16_t* squelch;
        const char* added;
    } kRows[] = {
        {nullptr, nullptr, 0, nullptr, ""},
        {u"", nullptr, 0, nullptr, " -ma -fa"},
        {u"-ft", nullptr, 0, nullptr, " -ma -ft"},
        {u"-fx", nullptr, 0, nullptr, " -ma -fx"},
        {u"-xt", nullptr, 0, nullptr, "-"},
        {u"-ft ", nullptr, 0, nullptr, "-"},
        {u"-fq", nullptr, 0, nullptr, "-"},
        {nullptr, u"0", 0, nullptr, " -mc"},
        {nullptr, u"1", 1, nullptr, " -mq"},
        {nullptr, u"2", 3, nullptr, ""},
        {nullptr, u"2", -1, nullptr, ""},
        {nullptr, u"3", 3, nullptr, "-"},
        {nullptr, nullptr, 0, u"-60", " --squelch -60"},
        {nullptr, nullptr, 0, u"loud", "-"},
        {u"-fs", u"2", 2, u"off", " -ma -fs -mg --squelch off"},
    };

    for (const auto& row : kRows) {
        dsd_session::RadioInput radio;
        radio.given = true;
        radio.is_map = true;
        const auto fill = [](dsd_session::OptionalText* setting, const char16_t* text) {
            setting->present = text != nullptr;
            setting->text = text != nullptr ? text : u"";
        };
        fill(&radio.decode_flag, row.flag);
        fill(&radio.modulation, row.modulation);
        fill(&radio.squelch, row.squelch);
        radio.modulation_number = row.number;
        std::string added;
        for (const Text& arg : plan::radio_settings_args(radio)) {
            added += ' ' + printable(arg);
        }
        expect_text("radio settings", radio.decode_flag.text + u' ' + radio.modulation.text + u' ' + radio.squelch.text,
                    plan::radio_settings_valid(radio) ? added : "-", row.added);
    }
}

} // namespace

int
session_plan_rule_tests() {
    test_options();
    test_many_options();
    test_keys();
    test_profiles_and_flags();
    test_squelches();
    test_frequencies();
    test_bandwidths();
    test_receivers();
    test_radio_settings();
    return g_failures;
}
