// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The session plan's file of scan targets and its table of protocols, by fixed examples and without Qt.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>

namespace {

using dsd_session::BuiltScanTargets;
using dsd_session::MessageId;
using dsd_session::OptionalText;
using dsd_session::ScanEntryInput;
using dsd_session::ScanEntryKind;
using dsd_session::ScanTargetsInput;
using dsd_session::Text;

void
expect(bool condition, int line) {
    if (!condition) {
        DSD_FPRINTF(stderr, "scan target assertion failed at line %d\n", line);
        std::abort();
    }
}

#define check(condition) expect(!!(condition), __LINE__)

const char* const kHead = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,keys_dec_csv,"
                          "p25_bandplan_csv,modulation,rtl_gain,label,options\n";

ScanEntryInput
target(const Text& id, const Text& decode_flag, const Text& freq_mhz) {
    ScanEntryInput entry;
    entry.id = id;
    entry.kind = ScanEntryKind::Target;
    entry.system.name = u"Site";
    entry.system.decode_flag = {true, decode_flag};
    entry.system.tuner.freq_mhz = freq_mhz;
    return entry;
}

ScanTargetsInput
list_of(std::initializer_list<ScanEntryInput> entries) {
    ScanTargetsInput list;
    list.source = u"usb";
    for (const ScanEntryInput& entry : entries) {
        list.entries.push_back(entry);
    }
    return list;
}

/* Whether a list of @p entry alone has the row @p row. */
bool
writes(const ScanEntryInput& entry, const std::string& row) {
    const BuiltScanTargets built = dsd_session::build_scan_targets(list_of({entry}));
    return built.refusal.message.id == MessageId::None && built.csv == kHead + row + "\n";
}

/* Whether it is refused by name with @p id and nothing beside it. */
bool
refuses(const ScanEntryInput& entry, MessageId id) {
    const BuiltScanTargets built = dsd_session::build_scan_targets(list_of({entry}));
    return built.refusal.message.id == id && built.refusal.name.present && built.refusal.name.text == entry.system.name
           && built.csv.empty() && built.paths.empty();
}

Text
sentence(const ScanEntryInput& entry) {
    const BuiltScanTargets built = dsd_session::build_scan_targets(list_of({entry}));
    const dsd_session::Message& message = built.refusal.message;
    return dsd_session::message_text(dsd_session::message_source(message.id), message.args);
}

void
test_whole_list() {
    ScanEntryInput first = target(u"a1", u"-ft  -^", u" 155.5 ");
    first.system.name = u" North \"1\" ";
    first.system.trunking = true;
    first.system.channel_csv = u"/f/c.csv";
    first.system.bandplan_csv = u"/f/b.csv";
    first.system.group_csv = u"/f/g h.csv";
    first.system.key_csv = u"/f/k.csv";
    first.system.source_csv = u"/f/names.csv";
    first.system.profile.keys_hex_csv = u"/f/k.csv";
    first.system.profile.keys_dec_csv = u"/f/d.csv";
    first.system.profile.reference = u"ref-1";
    first.system.profile.force = {true, 0};
    first.system.radio.given = true;
    first.system.radio.is_map = true;
    first.system.radio.squelch = {true, u"-60.4"};
    first.dwell_ms = {{true, 2500}, 2500};
    first.hold_ms = {{true, 900}, 900};
    first.system_gain_db = {{true, 30}, 30};
    ScanEntryInput off = target(u"!", u"", u"");
    off.enabled = false;
    ScanEntryInput second = target(u"a2", u"-fT", u"390.0125");
    second.system.name = u" ";

    ScanTargetsInput list = list_of({first, off, second});
    list.group_csv = u"/f/g h.csv";
    list.source_csv = u"/f/all.csv";
    const BuiltScanTargets built = dsd_session::build_scan_targets(list);
    check(built.refusal.message.id == MessageId::None && !built.refusal.name.present);
    check(
        built.csv
        == std::string(kHead)
               + "a1,p25-trunk,155500000,/f/c.csv,2500,900,,,/f/k.csv,/f/b.csv,,30,\"North '1'\",-^ -G \"/f/g h.csv\" "
                 "-K \"/f/k.csv\" -k \"/f/d.csv\" --no-force-key --key-profile-ref ref-1 --squelch -60\n"
                 "a2,tetra-dmo-conventional,390012500,,,,,,,,,,\"TETRA DMO \xC2\xB7 390.0125 MHz\",\n");
    check((built.paths
           == std::vector<Text>{u"/f/g h.csv", u"/f/all.csv", u"/f/c.csv", u"/f/b.csv", u"/f/k.csv", u"/f/d.csv"}));
    check(built.first_freq_mhz == u"155.5" && built.tetra);
    check((built.target_hz == std::vector<std::uint32_t>{155500000U, 390012500U}));
    check(built.warnings.size() == 2);
    check(built.warnings[0].message.id == MessageId::TargetSquelchRounded);
    check(built.warnings[0].message.args == std::vector<Text>{u"-60"});
    check(built.warnings[1].message.id == MessageId::TargetAliasesReplaced);
    check(built.warnings[1].name.present && built.warnings[1].name.text == u" North \"1\" ");
    check(!dsd_session::build_scan_targets(list_of({first})).tetra);
}

/* A refusal of the list or of an entry that names nothing is about nobody. The warnings before one stay. */
void
test_unnamed_refusals() {
    const auto refusal = [](const ScanTargetsInput& list) {
        const BuiltScanTargets built = dsd_session::build_scan_targets(list);
        check(built.csv.empty() && !built.refusal.name.present);
        return built.refusal.message.id;
    };
    ScanTargetsInput list = list_of({});
    check(dsd_session::scan_list_error(list) == MessageId::None && refusal(list) == MessageId::ScanListEmpty);
    list.group_csv = u"a,b";
    check(refusal(list) == MessageId::TargetPath);
    list.hold_ms = {true, 249};
    check(refusal(list) == MessageId::TargetTiming);
    list.source = u"udp";
    check(refusal(list) == MessageId::ScanListSource);

    ScanEntryInput entry = target(u"a", u"-ft", u"155.5");
    entry.kind = ScanEntryKind::MissingSystem;
    check(refusal(list_of({entry})) == MessageId::TargetSystemMissing);
    entry.kind = ScanEntryKind::None;
    check(refusal(list_of({entry})) == MessageId::TargetKind);

    ScanEntryInput warned = target(u"w", u"-fs", u"451");
    warned.system.source_csv = u"names.csv";
    const BuiltScanTargets built = dsd_session::build_scan_targets(list_of({warned, entry}));
    check(built.refusal.message.id == MessageId::TargetKind && built.warnings.size() == 1 && built.target_hz.empty());
}

/* One without a name of its own goes by its frequency, and one without either by nothing. */
void
test_who_a_note_is_about() {
    const auto who = [](const Text& name, const Text& mhz) {
        ScanEntryInput entry = target(u"!", u"-ft", mhz);
        entry.system.name = name;
        return dsd_session::build_scan_targets(list_of({entry})).refusal.name;
    };
    check(who(u" Site ", u"155.5").text == u" Site ");
    check(who(u"", u" 155.5 ").text == u"155.5 MHz" && who(u" \t", u"x").text == u"x MHz");
    check(!who(u"", u" ").present && who(u"Site", u"").present);

    ScanEntryInput warned = target(u"w", u"-fs", u"451");
    warned.system.name.clear();
    warned.system.source_csv = u"names.csv";
    const BuiltScanTargets built = dsd_session::build_scan_targets(list_of({warned}));
    check(built.warnings.size() == 1 && built.warnings[0].name.text == u"451 MHz");
}

void
test_places_and_names() {
    ScanEntryInput entry = target(u"a", u"-fp", u"155.5");
    check(refuses(entry, MessageId::TargetDecodeMode));
    entry = target(u"a", u"-fA", u"155.5");
    entry.system.trunking = true;
    check(sentence(entry) == u"Analog entries are conventional only; turn trunking off for this saved system.");
    entry.system.decode_flag.text = u"-fy";
    check(sentence(entry) == u"YSF (C4FM) entries are conventional only; turn trunking off for this saved system.");
    for (const char16_t* mhz : {u"", u"0.0000006", u"4294.9672954", u"155,5"}) {
        check(refuses(target(u"a", u"-ft", mhz), MessageId::TargetFrequency));
    }
    /* Rounded as a product, not digit by digit. */
    check(writes(target(u"a", u"-ft", u"155.8407754999999999"), "a,p25-conventional,155840776,,,,,,,,,,\"Site\","));
    for (const Text& id : {Text(), Text(u"a b"), Text(64, u'x'), Text(u"a\n"), Text(u"a\n\n")}) {
        check(refuses(target(id, u"-ft", u"155.5"), MessageId::TargetId));
    }
    check(writes(target(u"a_-9", u"-ft", u"155.5"), "a_-9,p25-conventional,155500000,,,,,,,,,,\"Site\","));

    const auto pair = [](const ScanEntryInput& first, const ScanEntryInput& second) {
        return dsd_session::build_scan_targets(list_of({first, second})).refusal.message.id;
    };
    check(pair(target(u"a", u"-ft", u"155.5"), target(u"b", u"-f1", u"155.50")) == MessageId::TargetDuplicate);
    check(pair(target(u"a", u"-ft", u"155.5"), target(u"a b", u"-ft", u"155.5")) == MessageId::TargetDuplicate);
    check(pair(target(u"a", u"-ft", u"155.5"), target(u"a", u"-fs", u"155.5")) == MessageId::TargetId);
    check(pair(target(u"a", u"-ft", u"155.5"), target(u"b", u"-fs", u"155.5")) == MessageId::None);
}

void
test_paths() {
    ScanEntryInput entry = target(u"a", u"-ft", u"155.5");
    entry.system.channel_csv = u"c.csv";
    check(refuses(entry, MessageId::TargetMapNeedsTrunk));
    entry.system.decode_flag.text = u"-fM";
    check(sentence(entry) == u"Analog entries take no channel map; remove it from this saved system.");
    entry = target(u"a", u"-fs", u"155.5");
    entry.system.trunking = true;
    entry.system.bandplan_csv = u"b.csv";
    check(refuses(entry, MessageId::TargetBandplan));
    for (const Text& path : {Text(u"a,b"), Text(u"a\"b"), Text(u"a\nb"), Text(u"a\rb"), Text(u"a\0b", 3),
                             Text({u'a', u',', 0xD800}), Text({0xDC00, u'"'})}) {
        entry = target(u"a", u"-fd", u"155.5");
        /* What a row leaves out has no say. */
        entry.system.key_csv = path;
        check(writes(entry, "a,dstar-conventional,155500000,,,,,,,,,,\"Site\","));
        entry.system.group_csv = path;
        check(refuses(entry, MessageId::TargetPath));
    }
    entry.system.group_csv = u"-g.csv";
    check(writes(entry, "a,dstar-conventional,155500000,,,,,,,,,,\"Site\",-G \"-g.csv\""));
}

void
test_keys() {
    ScanEntryInput entry = target(u"a", u"-fs", u"155.5");
    entry.system.key_type = u"hex";
    entry.system.key_value = u"0a:0a 0b0b0c";
    entry.system.force_key = {true, 2};
    entry.system.profile.dmr_tg_key_csv = u"m.csv";
    entry.system.profile.dmr_tg_key_clear = true;
    entry.system.profile.clear_keys = true;
    entry.system.profile.force = {true, 33};
    check(writes(entry, "a,dmr-conventional,155500000,,,,,,,,,,\"Site\",-H 0A0A0B0B0C --dmr-tg-key-csv \"m.csv\" "
                        "--dmr-tg-key-clear --no-decryption-keys --dmr-force-algid 21 -0"));
    entry.system.decode_flag.text = u"-fi";
    check(sentence(entry)
          == u"NXDN48 entries take no DMR talkgroup key map. Remove it from this saved system's decryption profile.");
    entry.system.profile.dmr_tg_key_csv.clear();
    check(refuses(entry, MessageId::TargetForcePrivacyOnly));
    entry.system.force_key = {true, 0};
    entry.system.profile.force = {true, 1};
    check(refuses(entry, MessageId::KeyNxdnAes));
    entry.system.key_type = u"basic";
    check(sentence(entry)
          == u"NXDN48 entries take no Motorola Basic Privacy key, only a Hytera / AES, RC4 / DES or scrambler key. "
             u"Choose another key type for this saved system or its decryption profile.");

    entry = target(u"a", u"-fm", u"155.5");
    entry.system.key_csv = u"k.csv";
    check(refuses(entry, MessageId::TargetKeyFile));
    entry.system.key_csv.clear();
    entry.system.key_type = u"rc4";
    check(sentence(entry).find(u"only a scrambler key.") != Text::npos);
    entry.system.key_type = u"scrambler";
    check(refuses(entry, MessageId::TargetKeyInvalid));
    entry.system.key_value = u" 17 ";
    entry.system.force_key = {true, 1};
    check(writes(entry, "a,dpmr-conventional,155500000,,,,,,,,,,\"Site\",-R 17 -4"));

    entry = target(u"a", u"-ft", u"155.5");
    entry.system.force_key = {true, 1};
    check(refuses(entry, MessageId::TargetForceNone));
    entry.system.force_key = {false, 0};
    check(refuses(entry, MessageId::ForceKey));
    entry.system.key_type = u"m17Aes";
    entry.system.key_value = u"0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D";
    entry.system.force_key = {true, 0};
    check(refuses(entry, MessageId::TargetKeyScope));
    entry.system.key_csv = u"k.csv";
    check(refuses(entry, MessageId::KeyConflict));
    entry.system.profile.mode = u"vendor";
    check(refuses(entry, MessageId::TargetVendorProfile));
    entry.system.profile.protocol = u"dmr";
    check(refuses(entry, MessageId::TargetProfileProtocol));
}

/* M17 has the session's keys: any of its own is refused. YSF and analog channels have none to use. */
void
test_keys_of_others() {
    std::vector<ScanEntryInput> keyed(10, target(u"a", u"-fz", u"145"));
    keyed[0].system.key_type = u"m17Aes";
    keyed[1].system.key_value = u"1";
    keyed[2].system.key_csv = u"k.csv";
    keyed[3].system.profile.keys_hex_csv = u"k.csv";
    keyed[4].system.profile.keys_dec_csv = u"k.csv";
    keyed[5].system.profile.reference = u"ref-1";
    keyed[6].system.profile.mode = u"direct";
    keyed[7].system.profile.clear_keys = true;
    keyed[8].system.profile.force = {true, 0};
    keyed[9].system.force_key = {true, 1};
    for (ScanEntryInput& entry : keyed) {
        check(refuses(entry, MessageId::TargetSessionKeys));
        entry.system.decode_flag.text = u"-fy";
        check(writes(entry, "a,ysf-conventional,145000000,,,,,,,,,,\"Site\","));
        entry.system.decode_flag.text = u"-fA";
        entry.system.group_csv = u"g.csv";
        check(writes(entry, "a,nfm-conventional,145000000,,,,,,,,,,\"Site\","));
    }
}

void
test_tuning() {
    ScanEntryInput entry = target(u"a", u"-mq", u"155.5");
    check(writes(entry, "a,p25-conventional,155500000,,,,,,,,cqpsk,,\"Site\","));
    entry.system.radio.given = true;
    entry.system.radio.is_map = true;
    entry.system.radio.modulation = {true, u"2"};
    entry.system.radio.modulation_number = 2;
    check(writes(entry, "a,p25-conventional,155500000,,,,,,,,gfsk,,\"Site\","));
    /* A setting whose text is one of the three and whose number is none. */
    for (const int number : {-1, 3}) {
        entry.system.radio.modulation_number = number;
        check(writes(entry, "a,p25-conventional,155500000,,,,,,,,cqpsk,,\"Site\","));
    }
    entry.modulation = u"c4fm";
    entry.gain_db = {{true, 0}, 0};
    entry.system_gain_db = {{true, 49}, 49};
    check(writes(entry, "a,p25-conventional,155500000,,,,,,,,c4fm,0,\"Site\","));
    entry.system_gain_db.checked.valid = false;
    check(refuses(entry, MessageId::TargetGain));
    entry.modulation = u"am";
    check(refuses(entry, MessageId::TargetModulation));
    entry.system.decode_flag.text = u"-fz";
    check(refuses(entry, MessageId::TargetNoModulation));
    entry.hold_ms = {{true, 600001}, 600001};
    check(refuses(entry, MessageId::TargetTiming));
    entry.system.radio.unknown_key = true;
    check(refuses(entry, MessageId::TargetRadioSettings));
}

void
test_squelches() {
    const struct {
        const char16_t* flag;
        const char16_t* saved;
        const char* written;
        bool warned;
    } kRows[] = {{u"-fA", u"noise+12", "noise+12", false},
                 {u"-fM", u"noise+12", "auto+12", false},
                 {u"-fA", u"auto", "auto+10", false},
                 {u"-fs", u"auto+5", "off", false},
                 {u"-fs", u"0", "off", false},
                 {u"-fs", u"-60", "-60", false},
                 {u"-fM", u"-60.5", "-61", true},
                 {u"-fs", u"-0.2", "-1", true},
                 {u"-fs", u"-130", "-120", true}};

    for (const auto& row : kRows) {
        ScanEntryInput entry = target(u"a", row.flag, u"155.5");
        entry.system.radio.given = true;
        entry.system.radio.is_map = true;
        entry.system.radio.squelch = {true, row.saved};
        const BuiltScanTargets built = dsd_session::build_scan_targets(list_of({entry}));
        const std::string ending = std::string(",\"Site\",--squelch ") + row.written + "\n";
        check(built.csv.size() > ending.size()
              && built.csv.compare(built.csv.size() - ending.size(), ending.size(), ending) == 0);
        check(built.warnings.size() == (row.warned ? 1U : 0U));
    }
}

void
test_analog_widths() {
    using dsd_session::saved_analog_width_hz;
    check(saved_analog_width_hz(u" --nfm-bandwidth-hz  12500 ", DSD_ANALOG_DEMOD_FM) == 12500);
    check(saved_analog_width_hz(u"--am-bandwidth-hz=8000", DSD_ANALOG_DEMOD_AM) == 8000);
    check(saved_analog_width_hz(u"--am-bandwidth-hz=8000", DSD_ANALOG_DEMOD_FM) == 0);
    check(saved_analog_width_hz(u"--nfm-bandwidth-hz 12500", -1) == 0);
    for (const char16_t* text : {u"", u"--nfm-bandwidth-hz", u"--nfm-bandwidth-hz=", u"--nfm-bandwidth-hz 1",
                                 u"--nfm-bandwidth-hz 12500 -v", u"--nfm-bandwidth-hz 0000012500"}) {
        check(saved_analog_width_hz(text, DSD_ANALOG_DEMOD_FM) == 0);
    }
    std::size_t words = 0;
    const auto found = dsd_session::analog_width_options(
        u"-v --nfm-bandwidth-hz 12500 --nfm-bandwidth-hz=x --nfm-bandwidth-hz", DSD_ANALOG_DEMOD_FM, &words);
    check(words == 5 && found.size() == 3);
    check(found[0].hz == 12500 && found[0].words == 2 && found[1].hz == 0 && found[1].words == 1
          && found[2].words == 1);

    /* A value that is the option again is both. */
    check(dsd_session::analog_width_options(u"--am-bandwidth-hz --am-bandwidth-hz 8000", DSD_ANALOG_DEMOD_AM, nullptr)
              .size()
          == 2);

    ScanEntryInput entry = target(u"a", u"-fA", u"155.5");
    entry.system.extra_args = u"--nfm-bandwidth-hz=12500";
    check(writes(entry, "a,nfm-conventional,155500000,,,,,,,,,,\"Site\",--nfm-bandwidth-hz 12500"));
    entry.system.decode_flag.text = u"-ft";
    check(refuses(entry, MessageId::TargetExtraArgs));
}

std::string
ascii(const Text& text) {
    std::string out;
    for (const char16_t unit : text) {
        out += static_cast<char>(unit);
    }
    return out;
}

/* Each receiver and each protocol has its rows, in the order of the entries. */
void
test_every_receiver_and_protocol() {
    std::vector<ScanEntryInput> entries;
    std::string rows;
    std::string reversed;
    for (const dsd_session::ScanProtocol& protocol : dsd_session::scan_protocols()) {
        const std::string number = std::to_string(entries.size() + 1);
        const Text id(number.begin(), number.end());
        entries.push_back(target(id, protocol.decode_flag, u"155.5"));
        const Text type = dsd_session::scan_protocol_type(protocol, false);
        const std::string row = number + "," + ascii(type) + ",155500000,,,,,,,,,,\"Site\",\n";
        rows += row;
        reversed.insert(0, row);
    }
    for (const char16_t* source : {u"usb", u"airspy", u"rtltcp"}) {
        ScanTargetsInput list = list_of({});
        list.entries = entries;
        list.source = source;
        check(dsd_session::build_scan_targets(list).csv == kHead + rows);
        std::reverse(list.entries.begin(), list.entries.end());
        check(dsd_session::build_scan_targets(list).csv == kHead + reversed);
    }
    ScanTargetsInput file = list_of({});
    file.entries = std::move(entries);
    file.source = u"file";
    check(dsd_session::build_scan_targets(file).refusal.message.id == MessageId::ScanListSource);
}

void
test_protocols() {
    using dsd_session::scan_protocol_by_id;
    using dsd_session::scan_protocol_for_flag;
    using dsd_session::scan_protocol_for_mode;
    using dsd_session::scan_protocol_for_type;
    for (const dsd_session::ScanProtocol& protocol : dsd_session::scan_protocols()) {
        check(scan_protocol_by_id(protocol.id) == &protocol);
        check(scan_protocol_for_flag(protocol.decode_flag) == &protocol);
        check(scan_protocol_for_mode(protocol.scan_class) == &protocol);
        check(scan_protocol_for_type(dsd_session::scan_protocol_type(protocol, false)) == &protocol);
        check((scan_protocol_for_type(dsd_session::scan_protocol_type(protocol, true)) == &protocol)
              == protocol.trunking);
    }
    check(scan_protocol_for_flag(u" -mq \t-^") == scan_protocol_by_id(u"p25"));
    check(scan_protocol_for_flag(u"-fm") != scan_protocol_for_flag(u"-fM")
          && scan_protocol_for_flag(u"-FM") == nullptr);
    check(scan_protocol_by_id(u"P25") == nullptr && scan_protocol_for_mode(u"P25") == scan_protocol_by_id(u"p25"));
    check(scan_protocol_for_type(u"DMR-Trun\u212A") == scan_protocol_by_id(u"dmr"));
    check(scan_protocol_for_mode(u"D-\u017Ftar") == scan_protocol_by_id(u"dstar"));
    check(scan_protocol_for_mode(u"tetra") == nullptr);
    check(dsd_session::scan_protocol_takes_keys(nullptr));
    check(!dsd_session::scan_protocol_takes_keys(scan_protocol_by_id(u"m17")));
}

/* The switches of the table are those that the engine's own parser takes in a row of the class. */
void
test_switches_match_the_engine() {
    const struct {
        unsigned key_switch;
        const char* options;
    } kSwitches[] = {{dsd_session::ScanKeyBasic, "-b 7"},
                     {dsd_session::ScanKeyHex, "-H 0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D0A0A0B0B0C0C0D0D"},
                     {dsd_session::ScanKeyRc4, "-1 0A0A0B0B0C"},
                     {dsd_session::ScanKeyScrambler, "-R 17"},
                     {dsd_session::ScanKeyHexFile, "-K h.csv"},
                     {dsd_session::ScanKeyDecFile, "-k d.csv"},
                     {dsd_session::ScanKeyDmrMap, "--dmr-tg-key-csv m.csv"},
                     {dsd_session::ScanKeyDmrMapClear, "--dmr-tg-key-clear"},
                     {dsd_session::ScanKeyClear, "--no-decryption-keys"},
                     {dsd_session::ScanKeyProfileRef, "--key-profile-ref 00000000-0000-4000-8000-000000000001"},
                     {dsd_session::ScanKeyForcePrivacy, "-4"},
                     {dsd_session::ScanKeyForceBasic, "-0"},
                     {dsd_session::ScanKeyForceAlgid, "--dmr-force-algid 21"},
                     {dsd_session::ScanKeyNoForce, "--no-force-key"},
                     {dsd_session::ScanKeyGroup, "-G g.csv"}};

    unsigned covered = 0U;
    for (const auto& row : kSwitches) {
        covered |= row.key_switch;
    }
    check(covered == dsd_session::kScanKeyAllSwitches);
    for (const dsd_session::ScanProtocol& protocol : dsd_session::scan_protocols()) {
        std::string scan_class;
        for (const char16_t unit : Text(protocol.scan_class)) {
            scan_class += static_cast<char>(unit);
        }
        dsd_scan_mode mode = DSD_SCAN_MODE_INHERIT;
        check(dsd_scan_mode_parse(scan_class.c_str(), &mode) == 0);
        for (const auto& row : kSwitches) {
            dsd_scan_options parsed;
            DSD_MEMSET(&parsed, 0, sizeof parsed);
            char error[192];
            const bool taken = dsd_scan_options_parse(row.options, mode, 1, &parsed, error, sizeof error) == 0;
            check(taken == ((protocol.key_switches & row.key_switch) != 0U));
        }
    }
}

} // namespace

int
main() {
    test_whole_list();
    test_unnamed_refusals();
    test_who_a_note_is_about();
    test_places_and_names();
    test_paths();
    test_keys();
    test_keys_of_others();
    test_tuning();
    test_squelches();
    test_analog_widths();
    test_every_receiver_and_protocol();
    test_protocols();
    test_switches_match_the_engine();
    (void)std::printf("scan targets hold\n");
    return 0;
}
