// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/config_entries.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/start_list.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/utf16.h>
#include <dsd-neo/runtime/config.h>
#include <functional>
#include <iterator>
#include <numeric>
#include <string>
#include <vector>

#include "../session/option_walk.h"
#include "../session/start_parts.h"
#include "../session/text_rules.h"
#include "start_plan.h"

namespace dsd_library {

namespace {

using dsd_session::ConfigEntry;

constexpr const char16_t* kConfigId = u"config.ini";

struct Named {
    const char16_t* value;
    const char16_t* name;
};

/* The modes of the window's picker (DECODE_MODES in Util.js). */
constexpr Named kModes[] = {{u"", u"Auto"},      {u"-ft", u"P25"},    {u"-mq", u"P25 LSM"}, {u"-fs", u"DMR"},
                            {u"-fi", u"NXDN48"}, {u"-fn", u"NXDN96"}, {u"-fm", u"dPMR"},    {u"-fd", u"D-STAR"},
                            {u"-fy", u"YSF"},    {u"-fz", u"M17"},    {u"-fT", u"TETRA"},   {u"-fA", u"NFM"},
                            {u"-fM", u"AM"}};

constexpr Named kReceivers[] = {{u"usb", u"USB"}, {u"airspy", u"Airspy"}, {u"rtltcp", u"RTL-TCP"},
                                {u"udp", u"UDP"}, {u"tcp", u"TCP"},       {u"file", u"file"}};

/* What the one of @p table with @p value is called, else @p other. */
template <std::size_t Count>
Text
name_in(const Named (&table)[Count], const Text& value, const char16_t* other) {
    const auto* const row =
        std::find_if(std::begin(table), std::end(table), [&value](const Named& known) { return value == known.value; });
    return row == std::end(table) ? other : row->name;
}

/* @p refusal, what a start would say first, as the end of its line; empty for nothing. */
Text
obstacle_of(const dsd_session::Message& refusal, bool has_frequency) {
    switch (refusal.id) {
        case dsd_session::MessageId::None: return {};
        case dsd_session::MessageId::SiteAvoided: return u"avoided in its site list";
        case dsd_session::MessageId::LibraryStartUnreadable: return u"your lists cannot be read whole";
        case dsd_session::MessageId::ScanDraft: return u"draft";
        case dsd_session::MessageId::Frequency:
            if (!has_frequency) {
                return u"no frequency";
            }
            break;
        default: break;
    }
    Text text = dsd_session::message_text(dsd_session::message_source(refusal.id), refusal.args);
    if (!text.empty() && text.back() == u'.') {
        text.pop_back();
    }
    return text;
}

StartEntry
system_entry(const Library& library, const Row& row, const StoredSettings* settings) {
    const StoredSystem system = read_system(row.fields);
    const SystemLook look = look_of(system, settings);
    StartEntry entry;
    entry.kind = StartKind::System;
    entry.id = row.uid;
    entry.name = system.name;
    entry.mode = look.trunked ? look.mode + u" trunked" : look.mode;
    entry.receiver = look.receiver;
    entry.hz = look.hz;
    entry.last_heard = system.last_heard;
    entry.obstacle = obstacle_of(start_refusal(library, row), !dsd_session::trim(system.freq_mhz).empty());
    return entry;
}

StartEntry
scan_entry(const Library& library, const Row& row) {
    const StoredScanList list = read_scan_list(row.fields);
    StartEntry entry;
    entry.kind = StartKind::ScanList;
    entry.id = row.uid;
    entry.name = list.name;
    entry.mode = u"scan list";
    entry.last_heard = list.last_heard;
    entry.obstacle = obstacle_of(scan_start_refusal(library, row), true);
    return entry;
}

const char16_t*
config_mode_name(dsdneoUserDecodeMode mode) {
    static const struct {
        dsdneoUserDecodeMode mode;
        const char16_t* name;
    } kNames[] = {{DSDCFG_MODE_UNSET, u""},        {DSDCFG_MODE_AUTO, u"Auto"},     {DSDCFG_MODE_P25P1, u"P25"},
                  {DSDCFG_MODE_P25P2, u"P25"},     {DSDCFG_MODE_DMR, u"DMR"},       {DSDCFG_MODE_DMR_MONO, u"DMR"},
                  {DSDCFG_MODE_NXDN48, u"NXDN48"}, {DSDCFG_MODE_NXDN96, u"NXDN96"}, {DSDCFG_MODE_X2TDMA, u"X2-TDMA"},
                  {DSDCFG_MODE_YSF, u"YSF"},       {DSDCFG_MODE_DSTAR, u"D-STAR"},  {DSDCFG_MODE_EDACS_PV, u"EDACS"},
                  {DSDCFG_MODE_DPMR, u"dPMR"},     {DSDCFG_MODE_M17, u"M17"},       {DSDCFG_MODE_TDMA, u"P25 and DMR"},
                  {DSDCFG_MODE_ANALOG, u"NFM"},    {DSDCFG_MODE_AM, u"AM"},         {DSDCFG_MODE_TETRA, u"TETRA"}};

    const auto* const row =
        std::find_if(std::begin(kNames), std::end(kNames), [mode](const auto& known) { return known.mode == mode; });
    return row == std::end(kNames) ? u"custom" : row->name;
}

const char16_t*
config_receiver_name(dsdneoUserInputSource source) {
    switch (source) {
        case DSDCFG_INPUT_UNSET: break;
        case DSDCFG_INPUT_PULSE: return u"audio";
        case DSDCFG_INPUT_RTL: return u"USB";
        case DSDCFG_INPUT_RTLTCP: return u"RTL-TCP";
        case DSDCFG_INPUT_SOAPY: return u"Soapy";
        case DSDCFG_INPUT_FILE: return u"file";
        case DSDCFG_INPUT_TCP: return u"TCP";
        case DSDCFG_INPUT_UDP: return u"UDP";
        case DSDCFG_INPUT_AIRSPY: return u"Airspy";
        case DSDCFG_INPUT_IQTCP:
        case DSDCFG_INPUT_IQUDP: return u"I/Q";
        case DSDCFG_INPUT_IFAUDIO: return u"IF";
    }
    return u"";
}

std::vector<std::size_t>
places(const std::vector<StartEntry>& entries, const std::function<bool(const StartEntry& entry)>& wanted) {
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (wanted(entries[i])) {
            out.push_back(i);
        }
    }
    return out;
}

/* A character that moves the cursor, ends a line or turns the writing direction. */
bool
is_control(char16_t c) {
    return c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0x061C || c == 0x200E || c == 0x200F
           || (c >= 0x2028 && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

/* @p profile, a name as its file has it, so that no other name gives the same and a screen shows all of it: each byte of
   what shown_text() shows otherwise is "\xNN", and so is the '\' of an "\x" that the name has itself. */
Text
profile_id(const std::string& profile) {
    static const char kDigits[] = "0123456789ABCDEF";
    Text out;
    for (std::size_t at = 0; at < profile.size();) {
        const std::size_t length = std::max<std::size_t>(
            dsd_utf8_sequence_len(profile.data() + at, profile.size() - at), 1U); /* 0 for no UTF-8 */
        const std::string bytes = profile.substr(at, length);
        const Text text = dsd_session::from_c_text(bytes);
        const bool is_plain = !text.empty() && dsd_session::c_text(text) == bytes
                              && std::none_of(text.begin(), text.end(), is_control)
                              && profile.compare(at, 2, "\\x") != 0;
        if (is_plain) {
            out += text;
        }
        for (std::size_t i = 0; !is_plain && i < bytes.size(); ++i) {
            const auto byte = static_cast<unsigned char>(bytes[i]);
            out += u"\\x";
            out += static_cast<char16_t>(kDigits[byte >> 4U]);
            out += static_cast<char16_t>(kDigits[byte & 15U]);
        }
        at += length;
    }
    return out;
}

/* Whether the typed @p options choose the input, or which Airspy it is. */
bool
chooses_receiver(const std::vector<Text>& options, const Text& source) {
    return dsd_session::chooses_input(options)
           || (source == u"airspy"
               && dsd_session::any_named(dsd_session::read_options(options).names, {u"--airspy-serial"}));
}

/* Whether a start takes the serial or the address of @p receiver. */
bool
is_taken(const dsd_session::OpenedReceiver& receiver) {
    if (receiver.source == u"usb") {
        return receiver.serial.empty() || dsd_session::rtl_serial_valid(receiver.serial);
    }
    if (receiver.source == u"airspy") {
        return dsd_session::airspy_serial_valid(receiver.serial);
    }
    return (receiver.source != u"rtltcp" && receiver.source != u"tcp")
           || dsd_session::endpoint_error(receiver.host, {true, 1}) == dsd_session::MessageId::None;
}

/* Whether calls are followed after the options @p names, when it was @p before them. */
bool
follows(const std::vector<Text>& names, bool before) {
    return std::accumulate(names.begin(), names.end(), before,
                           [](bool on, const Text& name) { return name == u"-T" || (on && name != u"-Y"); });
}

/* SystemLook::which of one that is taken. */
Text
which_one(const dsd_session::OpenedReceiver& receiver) {
    if (receiver.file_path.present && receiver.file_path.text.find(u"//") != Text::npos) {
        return {}; /* an address, which can have a password in any part of it */
    }
    if (receiver.file_path.present) {
        const Text file = receiver.file_path.text.substr(0, receiver.file_path.text.find(u'?'));
        return file.substr(file.find_last_of(u"/\\") + 1);
    }
    const Text port = receiver.port > 0 ? dsd_session::number(receiver.port) : Text();
    return receiver.host.empty() ? receiver.serial + port : receiver.host + u':' + port;
}

std::string
ago(std::int64_t count, const char* unit) {
    return std::to_string(count) + ' ' + unit + (count == 1 ? " ago" : "s ago");
}

} // namespace

SystemLook
look_of(const StoredSystem& system, const StoredSettings* settings) {
    SystemLook look;
    look.mode = name_in(kModes, system.decode_flag, u"custom");
    look.receiver = u"unknown";
    look.trunked = system.trunking;
    if (settings == nullptr) {
        return look;
    }
    dsd_session::SystemInput input = system_input(system);
    dsd_session::StartPrefs prefs;
    prefs.extra_args = settings->extra_args;
    const dsd_session::TypedStart start = dsd_session::typed_start(input, prefs);
    const Text extras = start.system.extra_args + u' ' + start.prefs.extra_args;
    const auto typed = dsd_session::read_options(dsd_session::words(extras));
    /* The decode options come before the system's own -T and the others after it, and the last one counts. */
    look.trunked = follows(dsd_session::read_options(dsd_session::words(start.system.decode_flag.text)).names, false);
    look.trunked = follows(typed.names, look.trunked || system.trunking);
    look.mode = name_in(kModes, start.system.decode_flag.text, u"custom");
    if (system.radio.decode_flag.present) { /* what was confirmed while listening comes last in a start */
        look.mode = name_in(kModes, start.system.radio.decode_flag.text, u"custom");
    } else if (!typed.modes.empty()) {
        look.mode = u"custom";
    }
    const bool is_radio = dsd_session::is_radio(input.tuner.source);
    if (is_radio && settings->receiver.damaged) {
        return look;
    }
    /* The receiver for all systems comes after every typed option. */
    if (!dsd_session::apply_app_receiver(&input.tuner, settings->receiver)
        && chooses_receiver(dsd_session::words(start.system.decode_flag.text + u' ' + extras), input.tuner.source)) {
        look.receiver = u"options";
        return look;
    }
    const dsd_session::OpenedReceiver opened = dsd_session::opened_receiver(input);
    if (!is_taken(opened)) {
        return look;
    }
    look.receiver = name_in(kReceivers, opened.source, u"");
    look.which = which_one(opened);
    look.hz = is_radio ? dsd_session::freq_hz(input.tuner.freq_mhz) : 0U;
    return look;
}

std::string
heard_ago(std::int64_t when, std::int64_t now) {
    if (when <= 0) {
        return "never";
    }
    const std::int64_t minutes = when < now ? (now - when) / 60 : 0;
    const std::int64_t days = minutes / 1440;
    if (minutes < 1) {
        return "just now";
    }
    if (minutes < 60) {
        return std::to_string(minutes) + " min ago";
    }
    if (days < 1) {
        return ago(minutes / 60, "hour");
    }
    if (days < 60) {
        return ago(days, "day");
    }
    return days < 720 ? ago(days / 30, "month") : ago(std::max<std::int64_t>(days / 365, 1), "year");
}

StartEntry
config_start_entry(const ConfigEntry& config) {
    StartEntry entry;
    entry.kind = StartKind::Config;
    entry.id = kConfigId;
    const std::size_t leaf = config.path.find_last_of("/\\");
    entry.name = dsd_session::from_c_text(leaf == std::string::npos ? config.path : config.path.substr(leaf + 1));
    if (!config.profile.empty()) {
        entry.id += u':' + profile_id(config.profile);
        entry.name += u':' + dsd_session::from_c_text(config.profile);
    }
    entry.mode = config_mode_name(config.mode);
    entry.receiver = config_receiver_name(config.source);
    entry.obstacle = dsd_session::from_c_text(config.refusal);
    entry.config_path = config.path;
    entry.config_profile = config.profile;
    return entry;
}

StartList
start_list(Library* library) {
    StartList out;
    out.status = library->load();
    if (out.status == Status::Ok) {
        const auto whole = [library](Store store) { return library->state(store) == StoredRows::State::Whole; };
        out.whole = whole(Store::Systems) && whole(Store::ScanLists);
        out.mark = library->mark();
        /* One that cannot be read at all has no row. */
        const bool has_settings = whole(Store::Settings);
        const StoredSettings settings =
            has_settings ? read_settings(library->rows(Store::Settings).front().fields) : StoredSettings();
        for (const Row& row : library->rows(Store::Systems)) {
            out.entries.push_back(system_entry(*library, row, has_settings ? &settings : nullptr));
        }
        const std::vector<Row>& lists = library->rows(Store::ScanLists);
        std::transform(lists.begin(), lists.end(), std::back_inserter(out.entries),
                       [library](const Row& row) { return scan_entry(*library, row); });
        const auto heard = [](const StartEntry& entry) { return std::max<std::int64_t>(entry.last_heard, 0); };
        std::stable_sort(out.entries.begin(), out.entries.end(),
                         [&heard](const StartEntry& a, const StartEntry& b) { return heard(a) > heard(b); });
    }
    const std::vector<ConfigEntry> configs = dsd_session::config_entries();
    std::transform(configs.begin(), configs.end(), std::back_inserter(out.entries), config_start_entry);
    return out;
}

std::vector<std::size_t>
entries_named(const std::vector<StartEntry>& entries, const Text& asked) {
    const Text folded = dsd_session::lower_ascii(asked);
    /* A config is not asked for by the name of its file, which can be that of a system. */
    const auto called = [](const StartEntry& entry) {
        return entry.kind != StartKind::Config ? entry.name
               : entry.config_profile.empty() ? entry.id
                                              : Text(kConfigId) + u':' + dsd_session::from_c_text(entry.config_profile);
    };
    const std::function<bool(const StartEntry& entry)> rules[] = {
        [&asked](const StartEntry& entry) { return !entry.id.empty() && full_id(entry) == asked; },
        [&asked](const StartEntry& entry) { return !entry.id.empty() && entry.id == asked; },
        [&](const StartEntry& entry) { return !asked.empty() && called(entry) == asked; },
        [&](const StartEntry& entry) { return !folded.empty() && dsd_session::lower_ascii(called(entry)) == folded; },
    };
    std::vector<std::size_t> found;
    for (const auto& rule : rules) {
        found = places(entries, rule);
        if (!found.empty()) {
            break;
        }
    }
    return found;
}

std::vector<std::size_t>
entries_with(const std::vector<StartEntry>& entries, const Text& part) {
    const Text folded = dsd_session::lower_ascii(part);
    return places(entries, [&folded](const StartEntry& entry) {
        return dsd_session::lower_ascii(entry.name).find(folded) != Text::npos;
    });
}

const char*
start_kind_name(StartKind kind) {
    switch (kind) {
        case StartKind::System: break;
        case StartKind::ScanList: return "scan";
        case StartKind::Config: return "config";
    }
    return "system";
}

Text
full_id(const StartEntry& entry) {
    return dsd_session::from_c_text(start_kind_name(entry.kind)) + u':' + entry.id;
}

std::string
shown_text(const Text& text) {
    Text out;
    for (const char16_t c : dsd_session::typed_text(text)) { /* without half of a surrogate pair */
        if (c == u'\t') {
            out += u"\\t";
        } else if (c == u'\n') {
            out += u"\\n";
        } else {
            out += is_control(c) ? u'\uFFFD' : c;
        }
    }
    return dsd_session::c_text(out);
}

Text
text_from_utf8(const std::string& bytes) {
    return dsd_session::from_c_text(bytes);
}

} // namespace dsd_library
