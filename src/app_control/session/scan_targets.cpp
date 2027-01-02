// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/core/power.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/analog_channel.h>
#include <dsd-neo/runtime/scan_mode.h>
#include <dsd-neo/runtime/scan_options.h>
#include <dsd-neo/runtime/squelch.h>
#include <iterator>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "text_rules.h"

namespace dsd_session {

namespace {

using Args = std::vector<Text>;

/* The direct keys a row can hold. */
constexpr struct ScopedKey {
    const char16_t* type;
    unsigned key_switch;
    const char16_t* option;
    const char16_t* name;
} kScopedKeys[] = {{u"basic", ScanKeyBasic, u"-b", u"Motorola Basic Privacy"},
                   {u"hex", ScanKeyHex, u"-H", u"Hytera / AES"},
                   {u"rc4", ScanKeyRc4, u"-1", u"RC4 / DES"},
                   {u"scrambler", ScanKeyScrambler, u"-R", u"scrambler"}};

constexpr unsigned kForcings = ScanKeyForcePrivacy | ScanKeyForceBasic | ScanKeyForceAlgid;

/* In the order of a radio setting's number. */
constexpr const char16_t* kModulations[] = {u"c4fm", u"cqpsk", u"gfsk"};

/* What the steps below find out about one target. */
struct Target {
    explicit Target(const ScanEntryInput& given) : entry(given), system(given.system) {}

    const ScanEntryInput& entry;
    const SystemInput& system;
    const ScanProtocol* protocol = nullptr;
    /* The words of the decode flag, one space between two. */
    Text decode;
    Text type;
    Text freq_mhz;
    std::uint32_t hz = 0;
    Text hz_text;
    /* A saved analog system's own channel width, 0 for none. */
    int width_hz = 0;
    Text modulation;
};

/* What the targets of one list share. */
struct Writer {
    explicit Writer(const ScanTargetsInput& given) : list(given) {}

    const ScanTargetsInput& list;
    std::set<Text> places;
    std::set<Text> ids;
    std::set<Text> files;
    /* The one that is written, by its place in the list; -1 before the first. */
    int entry = -1;
    Args rows;
    BuiltScanTargets out;
};

/* None. */
Message
nothing() {
    return {};
}

/* @p id about @p target, whose protocol is its %1. */
Message
about_protocol(MessageId id, const Target& target) {
    return {id, {target.protocol->label}};
}

/* The same with "Analog" for either analog protocol. */
Message
about_mode(MessageId id, const Target& target) {
    return target.protocol->analog_kind >= 0 ? Message{id, {u"Analog"}} : about_protocol(id, target);
}

Text
quoted(const Text& text) {
    return u'"' + text + u'"';
}

Text
joined(const Args& parts, const char16_t* between) {
    Text out;
    /* Its room is had at once: a text that grows leaves copies behind, and these can hold a key. */
    const std::size_t gap = std::char_traits<char16_t>::length(between);
    out.reserve(std::accumulate(parts.begin(), parts.end(), std::size_t{1},
                                [gap](std::size_t sum, const Text& part) { return sum + part.size() + gap; }));
    for (const Text& part : parts) {
        if (&part != &parts.front()) {
            out += between;
        }
        out += part;
    }
    return out;
}

/* Whether the words @p text, one space between two, have @p word among them. */
bool
has_word(const Text& text, const char16_t* word) {
    const std::vector<Text> given = words(text);
    return std::find(given.begin(), given.end(), word) != given.end();
}

bool
id_fits(const Text& id) {
    return !id.empty() && id.size() <= 63
           && id.find_first_not_of(u"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") == Text::npos;
}

/* Who a note about @p system is about: its name, or without one its frequency. */
OptionalText
note_name(const SystemInput& system) {
    if (!trim(system.name).empty()) {
        return {true, system.name};
    }
    const Text mhz = scan_entry_name({}, {}, system.tuner.freq_mhz);
    return {!mhz.empty(), mhz};
}

bool
timing_fits(const OptionalInt& ms) {
    return ms.valid && (ms.value == 0 || (ms.value >= 250 && ms.value <= 600000));
}

bool
gain_fits(const OptionalInt& db) {
    return db.valid && db.value >= -1 && db.value <= 49;
}

/* ---- What a target is ---- */

Message
find_mode(Target* target) {
    target->decode = simplify(target->system.decode_flag.text);
    target->protocol = scan_protocol_for_flag(target->decode);
    if (target->protocol == nullptr) {
        return {MessageId::TargetDecodeMode, {}};
    }
    if (!trim(target->system.extra_args).empty()) {
        target->width_hz = saved_analog_width_hz(target->system.extra_args, target->protocol->analog_kind);
        if (target->width_hz == 0) {
            return {MessageId::TargetExtraArgs, {}};
        }
    }
    if (!radio_settings_valid(target->system.radio)) {
        return {MessageId::TargetRadioSettings, {}};
    }
    if (target->system.trunking && !target->protocol->trunking) {
        return about_mode(MessageId::TargetTrunking, *target);
    }
    target->type = scan_protocol_type(*target->protocol, target->system.trunking);
    return nothing();
}

/* The frequency and the id, neither of which two targets can share. */
Message
find_place(Target* target, Writer* writer) {
    target->freq_mhz = trim(target->system.tuner.freq_mhz);
    double mhz = 0.0;
    (void)parse_real(target->freq_mhz, &mhz);
    const double hz = mhz * 1000000.0;
    if (freq_hz(target->freq_mhz) == 0U || hz < 1.0 || hz > 4294967295.0) {
        return {MessageId::TargetFrequency, {}};
    }
    target->hz = static_cast<std::uint32_t>(std::llround(hz));
    target->hz_text = from_c_text(std::to_string(target->hz));
    if (!writer->places.insert(target->type + target->hz_text).second) {
        return {MessageId::TargetDuplicate, {}};
    }
    if (!id_fits(target->entry.id) || !writer->ids.insert(target->entry.id).second) {
        return {MessageId::TargetId, {}};
    }
    return nothing();
}

void
note_path(const Text& path, Writer* writer) {
    if (!path.empty() && writer->files.insert(path).second) {
        writer->out.paths.push_back(path);
        writer->out.path_entries.push_back(writer->entry);
    }
}

/* Checks the files @p target names and lists those its row passes. */
Message
find_paths(const Target& target, Writer* writer) {
    const SystemInput& system = target.system;
    if (!system.channel_csv.empty() && !system.trunking) {
        return target.protocol->trunking ? Message{MessageId::TargetMapNeedsTrunk, {}}
                                         : about_mode(MessageId::TargetChannelMap, target);
    }
    if (!system.bandplan_csv.empty() && target.type != u"p25-trunk") {
        return {MessageId::TargetBandplan, {}};
    }
    std::vector<const Text*> named;
    if (target.protocol->analog_kind < 0) {
        named = {&system.channel_csv, &system.group_csv, &system.bandplan_csv};
        if (target.protocol->keys != ScanProtocolKeys::None) {
            named.insert(named.end(), {&system.key_csv, &system.profile.keys_hex_csv, &system.profile.keys_dec_csv,
                                       &system.profile.dmr_tg_key_csv});
        }
    }
    for (const Text* path : named) {
        if (!scan_path_fits(*path)) {
            return {MessageId::TargetPath, {}};
        }
        note_path(*path, writer);
    }
    return nothing();
}

/* ---- Its keys ---- */

/* The key of @p type; null for one no row can hold, and for none. */
const ScopedKey*
scoped_key(const Text& type) {
    const auto* const key = std::find_if(std::begin(kScopedKeys), std::end(kScopedKeys),
                                         [&type](const ScopedKey& known) { return type == known.type; });
    return key == std::end(kScopedKeys) ? nullptr : key;
}

/* Whether @p system, its decryption profile in it, has any key setting. */
bool
has_keys(const SystemInput& system) {
    const ProfileInput& profile = system.profile;
    const std::array<const Text*, 8> texts{&system.key_type,      &system.key_value,     &system.key_csv,
                                           &profile.keys_hex_csv, &profile.keys_dec_csv, &profile.dmr_tg_key_csv,
                                           &profile.reference,    &profile.mode};
    /* A profile's forcing is a setting of its own whatever its value, "none" too. */
    return std::any_of(texts.begin(), texts.end(), [](const Text* text) { return !text->empty(); })
           || profile.clear_keys || profile.force.valid || (system.force_key.valid && system.force_key.value != 0);
}

unsigned
wanted_forcings(const SystemInput& system) {
    unsigned wanted = 0U;
    if (system.force_key.valid) {
        wanted |= system.force_key.value == 1 ? ScanKeyForcePrivacy : 0U;
        wanted |= system.force_key.value == 2 ? ScanKeyForceBasic : 0U;
    }
    if (system.profile.force.valid) {
        wanted |= system.profile.force.value == 1 ? ScanKeyForcePrivacy : 0U;
        wanted |= system.profile.force.value > 1 ? ScanKeyForceAlgid : 0U;
    }
    return wanted;
}

/* The ScanKeySwitch bits that @p system asks for and a protocol with keys can lack. */
unsigned
wanted_switches(const SystemInput& system) {
    const ProfileInput& profile = system.profile;
    unsigned wanted = wanted_forcings(system);
    const ScopedKey* key = scoped_key(system.key_type);
    wanted |= key == nullptr ? 0U : key->key_switch;
    wanted |= profile.keys_hex_csv.empty() ? 0U : ScanKeyHexFile;
    wanted |= profile.keys_dec_csv.empty() ? 0U : ScanKeyDecFile;
    wanted |= system.key_csv.empty() ? 0U : ScanKeyHexFile;
    wanted |= profile.dmr_tg_key_csv.empty() ? 0U : ScanKeyDmrMap;
    return wanted;
}

/* "a scrambler key", "a Hytera / AES or RC4 / DES key": the direct keys a row of @p taken switches can hold. */
Text
taken_keys(unsigned taken) {
    Args names;
    for (const ScopedKey& key : kScopedKeys) {
        if ((taken & key.key_switch) != 0U) {
            names.emplace_back(key.name);
        }
    }
    const Text last = names.back();
    names.pop_back();
    return u"a " + (names.empty() ? last : joined(names, u", ") + u" or " + last) + u" key";
}

/* Why the row of @p target cannot hold a key setting of its system: the first that its protocol does not take. */
Message
refused_switch(const Target& target) {
    const unsigned taken = target.protocol->key_switches;
    const unsigned refused = wanted_switches(target.system) & ~taken;
    const auto* const key =
        std::find_if(std::begin(kScopedKeys), std::end(kScopedKeys),
                     [refused](const ScopedKey& known) { return (refused & known.key_switch) != 0U; });
    if (key != std::end(kScopedKeys)) {
        return {MessageId::TargetKeyType, {target.protocol->label, key->name, taken_keys(taken)}};
    }
    if ((refused & (ScanKeyHexFile | ScanKeyDecFile)) != 0U) {
        return about_protocol(MessageId::TargetKeyFile, target);
    }
    if ((refused & ScanKeyDmrMap) != 0U) {
        return about_protocol(MessageId::TargetKeyMap, target);
    }
    if ((refused & kForcings) != 0U) {
        return about_protocol((taken & ScanKeyForcePrivacy) != 0U ? MessageId::TargetForcePrivacyOnly
                                                                  : MessageId::TargetForceNone,
                              target);
    }
    return nothing();
}

Message
direct_key_error(const Target& target) {
    const SystemInput& system = target.system;
    const bool file =
        !system.key_csv.empty() || !system.profile.keys_hex_csv.empty() || !system.profile.keys_dec_csv.empty();
    if (file && (!system.key_type.empty() || !system.key_value.empty())) {
        return error_message(SessionArgsError::KeyConflict);
    }
    if (!key_valid(system.key_type, system.key_value)) {
        return {MessageId::TargetKeyInvalid, {}};
    }
    const MessageId width = key_protocol_error(target.protocol->profile_protocol, system.key_type, system.key_value);
    if (width != MessageId::None) {
        return {width, {}};
    }
    const OptionalInt& force = system.force_key;
    return force.valid && force.value >= 0 && force.value <= 2 ? nothing() : error_message(SessionArgsError::ForceKey);
}

void
append_file_option(Args* options, const char16_t* option, const Text& path) {
    if (!path.empty()) {
        options->emplace_back(option);
        options->push_back(quoted(path));
    }
}

void
append_profile(Args* options, const Target& target) {
    const ProfileInput& profile = target.system.profile;
    append_file_option(options, u"-K", profile.keys_hex_csv);
    append_file_option(options, u"-k", profile.keys_dec_csv);
    append_file_option(options, u"--dmr-tg-key-csv", profile.dmr_tg_key_csv);
    if (profile.dmr_tg_key_clear && (target.protocol->key_switches & ScanKeyDmrMapClear) != 0U) {
        options->emplace_back(u"--dmr-tg-key-clear");
    }
    if (profile.clear_keys) {
        options->emplace_back(u"--no-decryption-keys");
    }
    if (profile.force.valid && profile.force.value > 1) {
        options->emplace_back(u"--dmr-force-algid");
        options->push_back(hex_number(profile.force.value));
    } else if (profile.force.valid && profile.force.value >= 0) {
        options->emplace_back(profile.force.value == 1 ? u"-4" : u"--no-force-key");
    }
    if (!profile.reference.empty()) {
        options->emplace_back(u"--key-profile-ref");
        options->push_back(profile.reference);
    }
}

/* Appends the key options of a row whose protocol takes keys, its talkgroup file before them. */
Message
append_keys(Args* options, const Target& target) {
    const SystemInput& system = target.system;
    Message error = direct_key_error(target);
    if (error.id != MessageId::None) {
        return error;
    }
    append_file_option(options, u"-G", system.group_csv);
    if (!system.key_type.empty()) {
        const ScopedKey* key = scoped_key(system.key_type);
        if (key == nullptr) {
            return {MessageId::TargetKeyScope, {}};
        }
        options->emplace_back(key->option);
        options->push_back(key_value_normalize(system.key_type, system.key_value));
    }
    append_profile(options, target);
    if (system.force_key.value != 0) {
        options->emplace_back(system.force_key.value == 1 ? u"-4" : u"-0");
    }
    return nothing();
}

/* Why a row whose protocol takes keys cannot have the decryption profile of @p system; None for none. */
MessageId
profile_error(const SystemInput& system) {
    if (!profile_compatible(system)) {
        return MessageId::TargetProfileProtocol;
    }
    return system.profile.mode == u"vendor" ? MessageId::TargetVendorProfile : MessageId::None;
}

/* Appends the options a digital row has before its squelch. A profile of another protocol is named as that, not by a
   switch it happens to have. */
Message
append_decoding(Args* options, const Target& target) {
    if (has_word(target.decode, u"-^")) {
        options->emplace_back(u"-^");
    }
    if (!scan_protocol_takes_keys(target.protocol)) {
        if (target.protocol->keys == ScanProtocolKeys::Session && has_keys(target.system)) {
            return about_protocol(MessageId::TargetSessionKeys, target);
        }
        append_file_option(options, u"-G", target.system.group_csv);
        return nothing();
    }
    const MessageId profile = profile_error(target.system);
    Message refused = profile != MessageId::None ? Message{profile, {}} : refused_switch(target);
    return refused.id != MessageId::None ? refused : append_keys(options, target);
}

/* ---- Its tuning ---- */

/* The entry's modulation, else the one of the system's radio settings, else CQPSK for P25's simulcast preset. */
Message
find_modulation(Target* target) {
    const RadioInput& radio = target->system.radio;
    if (!target->protocol->modulation) {
        return radio.modulation.present && target->protocol->analog_kind < 0
                   ? about_protocol(MessageId::TargetNoModulation, *target)
                   : nothing();
    }
    target->modulation = target->entry.modulation;
    if (target->modulation.empty() && radio.modulation.present && radio.modulation_number >= 0
        && radio.modulation_number <= 2) {
        target->modulation = kModulations[radio.modulation_number];
    }
    if (target->modulation.empty() && has_word(target->decode, u"-mq")) {
        target->modulation = u"cqpsk";
    }
    const bool known =
        std::find(std::begin(kModulations), std::end(kModulations), target->modulation) != std::end(kModulations);
    return known || target->modulation.empty() ? nothing() : Message{MessageId::TargetModulation, {}};
}

Message
find_tuning(Target* target) {
    if (!timing_fits(target->entry.dwell_ms.checked) || !timing_fits(target->entry.hold_ms.checked)) {
        return {MessageId::TargetTiming, {}};
    }
    Message modulation = find_modulation(target);
    if (modulation.id != MessageId::None) {
        return modulation;
    }
    return gain_fits(target->entry.gain_db.checked) && gain_fits(target->entry.system_gain_db.checked)
               ? nothing()
               : Message{MessageId::TargetGain, {}};
}

/* ---- Its row ---- */

/* The value of --squelch in the row of @p target, empty for none; @p rounded: whether it is not the saved level. */
Text
row_squelch(const Target& target, bool* rounded) {
    const OptionalText& saved = target.system.radio.squelch;
    if (!saved.present) {
        return {};
    }
    dsd_squelch_setting setting{};
    (void)dsd_squelch_setting_parse(c_text(saved.text).c_str(), &setting, nullptr, 0); /* find_mode() checked it. */
    const bool dynamic = dsd_squelch_setting_is_dynamic(&setting) != 0;
    if (dsd_squelch_setting_is_off(&setting) != 0 || (dynamic && target.protocol->analog_kind < 0)) {
        return Text(u"off", 3); /* with its length, or GCC 15 warns of an overlong read when it links */
    }
    if (dynamic) {
        const bool noise =
            setting.mode == DSD_SQUELCH_MODE_NOISE && target.protocol->analog_kind == DSD_ANALOG_DEMOD_FM;
        return (noise ? u"noise+" : u"auto+") + number(setting.margin_db);
    }
    int db = -1;
    (void)dsd_squelch_level_whole_db(setting.level, &db);
    *rounded = dsd_squelch_level_is_whole_db(setting.level, nullptr) == 0;
    return number(db);
}

const char16_t*
width_option(int kind) {
    return kind == DSD_ANALOG_DEMOD_AM ? u"--am-bandwidth-hz" : u"--nfm-bandwidth-hz";
}

/* The name the target is heard by, never empty, in one quoted cell: the engine shortens it. */
Text
label_cell(const Target& target) {
    Text name = scan_entry_name(target.system.name, target.protocol->label, target.freq_mhz);
    std::replace(name.begin(), name.end(), u'"', u'\'');
    std::replace(name.begin(), name.end(), u'\r', u' ');
    std::replace(name.begin(), name.end(), u'\n', u' ');
    return quoted(name);
}

/* Empty for 0, which leaves the time to the list. */
Text
time_cell(int ms) {
    return ms == 0 ? Text() : number(ms);
}

/* The parser takes the quotes around a cell but does not read a doubled one, so the paths in the options keep theirs as
   they are. */
Text
row_text(const Target& target, const Args& options) {
    const SystemInput& system = target.system;
    const ScanEntryInput& entry = target.entry;
    const int gain = entry.gain_db.written >= 0 ? entry.gain_db.written : entry.system_gain_db.written;
    const bool full = target.protocol->keys == ScanProtocolKeys::Full;
    Args cells{entry.id,
               target.type,
               target.hz_text,
               system.channel_csv,
               time_cell(entry.dwell_ms.written),
               time_cell(entry.hold_ms.written),
               Text(),
               full && system.key_csv_hex ? system.key_csv : Text(),
               full && !system.key_csv_hex ? system.key_csv : Text(),
               system.bandplan_csv,
               target.modulation,
               gain >= 0 ? number(gain) : Text(),
               label_cell(target)};
    cells.push_back(joined(options, u" ")); /* not in the list above, which would be copied */
    Text row = joined(cells, u",") + u'\n';
    erase_args(&cells);
    return row;
}

/* Writes the row of @p target, whose options so far are @p options, and what goes with it. */
void
write_target(const Target& target, Args* options, Writer* writer) {
    BuiltScanTargets& out = writer->out;
    const OptionalText name = note_name(target.system);
    if (target.width_hz > 0) {
        options->emplace_back(width_option(target.protocol->analog_kind));
        options->push_back(number(target.width_hz));
    }
    bool rounded = false;
    const Text squelch = row_squelch(target, &rounded);
    if (!squelch.empty()) {
        options->emplace_back(u"--squelch");
        options->push_back(squelch);
    }
    if (rounded) {
        out.warnings.push_back({{MessageId::TargetSquelchRounded, {squelch}}, name});
    }
    if (!target.system.source_csv.empty() && target.system.source_csv != writer->list.source_csv) {
        out.warnings.push_back({{MessageId::TargetAliasesReplaced, {}}, name});
    }
    writer->rows.push_back(row_text(target, *options));
    if (out.target_hz.empty()) {
        out.first_freq_mhz = target.freq_mhz;
    }
    out.target_hz.push_back(target.hz);
    out.tetra = out.tetra || target.protocol == scan_protocol_by_id(u"tetra_dmo");
    if (target.protocol->analog_kind >= 0) {
        const SystemInput& system = target.system;
        out.analog.push_back({system.name.empty() ? system.tuner.freq_mhz + u" MHz" : system.name,
                              target.protocol->analog_kind, target.width_hz});
    }
}

/* Writes the target of @p entry, or says why it cannot be one. */
ScanNote
add_target(const ScanEntryInput& entry, Writer* writer) {
    if (entry.kind != ScanEntryKind::Target) {
        const bool missing = entry.kind == ScanEntryKind::MissingSystem;
        return {{missing ? MessageId::TargetSystemMissing : MessageId::TargetKind, {}}, {}};
    }
    Target target(entry);
    Args options;
    Message error = find_mode(&target);
    if (error.id == MessageId::None) {
        error = find_place(&target, writer);
    }
    if (error.id == MessageId::None) {
        error = find_paths(target, writer);
    }
    /* An analog channel has nothing to decrypt and no talkgroups, so what its system has of them is left out. */
    if (error.id == MessageId::None && target.protocol->analog_kind < 0) {
        error = append_decoding(&options, target);
    }
    if (error.id == MessageId::None) {
        error = find_tuning(&target);
    }
    if (error.id == MessageId::None) {
        write_target(target, &options, writer);
    }
    erase_args(&options);
    return error.id == MessageId::None ? ScanNote{} : ScanNote{std::move(error), note_name(entry.system)};
}

void
erase_text(std::string* text) {
    if (!text->empty()) {
        DSD_SECURE_ZERO(&(*text)[0], text->size());
    }
    text->clear();
}

/* @p rows as one file. Its room is had at once, or the text would leave copies behind as it grows. */
void
write_file(const Args& rows, std::string* csv) {
    const std::string head = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv,keys_dec_csv,"
                             "p25_bandplan_csv,modulation,rtl_gain,label,options\n";
    const std::size_t units = std::accumulate(rows.begin(), rows.end(), head.size(),
                                              [](std::size_t sum, const Text& row) { return sum + row.size(); });
    csv->reserve(units * 3);
    *csv = head;
    for (const Text& row : rows) {
        append_c_text(row, csv);
    }
}

BuiltScanTargets
refused_targets(ScanNote refusal, std::vector<ScanNote> warnings) {
    BuiltScanTargets out;
    out.refusal = std::move(refusal);
    out.warnings = std::move(warnings);
    return out;
}

} // namespace

BuiltScanTargets::~BuiltScanTargets() { erase_text(&csv); }

bool
scan_path_fits(const Text& path) {
    return path.find(u'\0') == Text::npos && path.find_first_of(u",\"\r\n") == Text::npos;
}

Text
scan_entry_name(const Text& name, const Text& label, const Text& freq_mhz) {
    Text out = trim(name);
    if (!out.empty()) {
        return out;
    }
    const Text mhz = trim(freq_mhz);
    if (mhz.empty()) {
        return label;
    }
    out = label.empty() ? Text() : label + u" \u00B7 ";
    return out + mhz + u" MHz";
}

MessageId
scan_list_error(const ScanTargetsInput& list) {
    if (list.source != u"usb" && list.source != u"airspy" && list.source != u"rtltcp") {
        return MessageId::ScanListSource;
    }
    if (!timing_fits(list.dwell_ms) || !timing_fits(list.hold_ms)) {
        return MessageId::TargetTiming;
    }
    return scan_path_fits(list.group_csv) && scan_path_fits(list.source_csv) ? MessageId::None : MessageId::TargetPath;
}

ScanNote
scan_profile_refusal(const ScanTargetsInput& list) {
    for (const ScanEntryInput& entry : list.entries) {
        if (!entry.enabled || entry.kind != ScanEntryKind::Target
            || !scan_protocol_takes_keys(scan_protocol_for_flag(simplify(entry.system.decode_flag.text)))) {
            continue;
        }
        const MessageId error = profile_error(entry.system);
        if (error != MessageId::None) {
            return {{error, {}}, note_name(entry.system)};
        }
    }
    return {};
}

BuiltScanTargets
build_scan_targets(const ScanTargetsInput& list) {
    ScanNote refusal;
    refusal.message.id = scan_list_error(list);
    if (refusal.message.id != MessageId::None) {
        return refused_targets(std::move(refusal), {});
    }
    Writer writer(list);
    for (const Text* path : {&list.group_csv, &list.source_csv}) {
        note_path(*path, &writer);
    }
    for (const ScanEntryInput& entry : list.entries) {
        ++writer.entry;
        if (entry.enabled) {
            refusal = add_target(entry, &writer);
        }
        if (refusal.message.id != MessageId::None) {
            break;
        }
    }
    const int refused = refusal.message.id != MessageId::None ? writer.entry : -1;
    if (refused < 0 && writer.rows.empty()) {
        refusal.message.id = MessageId::ScanListEmpty;
    }
    if (refusal.message.id != MessageId::None) {
        erase_args(&writer.rows);
        BuiltScanTargets out = refused_targets(std::move(refusal), std::move(writer.out.warnings));
        out.refused_entry = refused;
        return out;
    }
    write_file(writer.rows, &writer.out.csv);
    erase_args(&writer.rows);
    return std::move(writer.out);
}

std::vector<AnalogWidthOption>
analog_width_options(const Text& options, int kind, std::size_t* word_count) {
    const Text name = width_option(kind);
    const std::vector<Text> given = words(options);
    std::vector<AnalogWidthOption> found;
    for (std::size_t i = 0; i < given.size(); ++i) {
        Text value;
        AnalogWidthOption option;
        option.words = 1;
        if (given[i] == name && i + 1 < given.size()) {
            value = given[i + 1];
            option.words = 2;
        } else if (given[i].compare(0, name.size() + 1, name + u'=') == 0) {
            value = given[i].substr(name.size() + 1);
        } else if (given[i] != name) {
            continue;
        }
        if (value.size() <= 9 && value.find_first_not_of(u"0123456789") == Text::npos) {
            (void)parse_int(value, &option.hz);
        }
        found.push_back(option);
    }
    if (word_count != nullptr) {
        *word_count = given.size();
    }
    return found;
}

int
saved_analog_width_hz(const Text& extra_args, int kind) {
    if (kind != DSD_ANALOG_DEMOD_FM && kind != DSD_ANALOG_DEMOD_AM) {
        return 0;
    }
    std::size_t word_count = 0;
    const std::vector<AnalogWidthOption> found = analog_width_options(extra_args, kind, &word_count);
    if (found.size() != 1 || found[0].words != word_count) {
        return 0;
    }
    /* The parser of a row's options says which widths the engine takes. */
    const std::string text = c_text(width_option(kind) + Text(u" ") + number(found[0].hz));
    const unsigned mode = kind == DSD_ANALOG_DEMOD_AM ? DSD_SCAN_MODE_AM : DSD_SCAN_MODE_NFM;
    dsd_scan_options parsed;
    DSD_MEMSET(&parsed, 0, sizeof parsed);
    char error[192];
    return dsd_scan_options_parse(text.c_str(), mode, 1, &parsed, error, sizeof error) == 0
               ? parsed.values.channel_bw_hz
               : 0;
}

} // namespace dsd_session
