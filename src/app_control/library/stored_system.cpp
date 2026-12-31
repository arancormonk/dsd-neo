// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/dmr_t3_view.h>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "record_table.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using S = StoredSystem;
using dsd_session::DmrChannel;
using dsd_session::RadioInput;

/* ---- Fields with a rule of their own ---- */

/* A whole number or a text of digits; anything else names no port. */
void
read_port(const Json& stored, S* system) {
    const Value value = value_of(stored);
    const bool number = value.kind == Kind::Whole || (value.kind == Kind::String && only_digits(value.text));
    if (!number || !int_of(value, &system->port)) {
        system->port = 0;
    }
}

/* Held to what the editor offers. */
void
read_gain(const Json& stored, S* system) {
    int gain = system->gain_db;
    if (int_of(value_of(stored), &gain)) {
        system->gain_db = std::min(std::max(gain, -1), 49);
    }
}

void
read_bias_tee(const Json& stored, S* system) {
    const Value value = value_of(stored);
    int mode = -1;
    if (value.kind == Kind::Flag) {
        mode = value.flag ? 1 : -1;
    } else if (!int_of(value, &mode) || mode < -1 || mode > 1) {
        mode = -1;
    }
    system->bias_tee = mode;
}

/* The P25 simulcast mode was once stored as "-f1 -mq", which held it to Phase 1. */
void
read_decode_flag(const Json& stored, S* system) {
    take(stored, &system->decode_flag);
    if (system->decode_flag == u"-f1 -mq") {
        system->decode_flag = u"-mq";
    }
}

bool
knows_radio(const Text& member) {
    return member == u"decodeFlag" || member == u"modulation" || member == u"squelch";
}

dsd_session::OptionalText
optional_text(const Fields& fields, const char16_t* key) {
    dsd_session::OptionalText out;
    out.present = fields.count(key) != 0;
    out.text = text_of(value_in(fields, key));
    return out;
}

void
read_radio(const Json& stored, S* system) {
    const Fields settings = members_of(stored);
    RadioInput& radio = system->radio;
    radio.decode_flag = optional_text(settings, u"decodeFlag");
    radio.modulation = optional_text(settings, u"modulation");
    (void)int_of(value_in(settings, u"modulation"), &radio.modulation_number);
    radio.squelch = optional_text(settings, u"squelch");
    radio.unknown_key = std::any_of(settings.begin(), settings.end(),
                                    [](const Fields::value_type& s) { return !knows_radio(s.first); });
}

bool
same_radio(const S& a, const S& b) {
    return same(a.radio.decode_flag, b.radio.decode_flag) && same(a.radio.modulation, b.radio.modulation)
           && a.radio.modulation_number == b.radio.modulation_number && same(a.radio.squelch, b.radio.squelch);
}

/* The channels of the user's own channel map: the first of each number counts, one that is not right is left out. */
void
read_dmr_channels(const Json& stored, S* system) {
    std::map<int, std::int64_t> channels;
    for (const Json& element : elements_of(stored)) {
        const Fields entry = members_of(element);
        const Value lpcn = value_in(entry, u"lpcn");
        const Value hz = value_in(entry, u"hz");
        const bool number_ok = lpcn.kind == Kind::Whole && lpcn.whole >= 1 && lpcn.whole <= DSD_UI_DMR_T3_ROWS - 2;
        const bool hz_ok = hz.kind == Kind::Whole
                           && (hz.whole == 0 || (hz.whole >= DSD_UI_DMR_T3_MIN_HZ && hz.whole <= DSD_UI_DMR_T3_MAX_HZ));
        if (number_ok && hz_ok && channels.size() < DSD_UI_DMR_T3_OVERLAY_MAX_ROWS) {
            channels.emplace(static_cast<int>(lpcn.whole), hz.whole);
        }
    }
    for (const auto& channel : channels) {
        DmrChannel out;
        out.lpcn = channel.first;
        out.hz = channel.second;
        system->dmr_channels.push_back(out);
    }
}

/* The site's frequencies in order, each once; one that is none takes the others with it. */
void
read_site_freqs(const Json& stored, S* system) {
    constexpr std::int64_t kMinHz = 100000;
    constexpr std::int64_t kMaxHz = 2147483647;
    std::set<std::int64_t> freqs;
    for (const Json& element : elements_of(stored)) {
        const Value hz = value_of(element);
        if (hz.kind != Kind::Whole || hz.whole < kMinHz || hz.whole > kMaxHz) {
            return;
        }
        freqs.insert(hz.whole);
    }
    system->site_freqs_hz.assign(freqs.begin(), freqs.end());
}

/* ---- The place ---- */

bool
knows_place(const Text& member) {
    return member == u"states" || member == u"counties" || member == u"candidateStates";
}

/* A RadioReference id: a whole number from 1 up, in @p id. */
bool
place_id(const Value& value, int* id) {
    return value.kind == Kind::Whole && value.whole >= 1 && int_of(value, id);
}

/* A state or a county in @p entry, with its name and, for a county, its state if it has them. */
bool
place_entry(const Json& stored, const char16_t* id_key, int* id, Fields* entry) {
    const Fields members = members_of(stored);
    if (!place_id(value_in(members, id_key), id)) {
        return false;
    }
    (*entry)[id_key] = whole_json(*id);
    if (members.count(u"name") != 0) {
        const Value name = value_in(members, u"name");
        if (name.kind != Kind::String || name.text.size() > 128) {
            return false;
        }
        if (!name.text.empty()) {
            (*entry)[u"name"] = text_json(name.text);
        }
    }
    if (members.count(u"stid") != 0) {
        int state = 0;
        if (!place_id(value_in(members, u"stid"), &state)) {
            return false;
        }
        (*entry)[u"stid"] = whole_json(state);
    }
    return true;
}

/* The list @p key of @p place, at most @p most long; one left out is empty. */
bool
place_list(const Fields& place, const char16_t* key, std::size_t most, std::vector<Json>* out) {
    const auto field = place.find(key);
    return field == place.end()
           || (value_of(field->second).kind == Kind::List && (*out = elements_of(field->second)).size() <= most);
}

/* The states or the counties, each id once: a second one adds what the first has not. */
bool
place_entries(const Fields& place, const char16_t* key, const char16_t* id_key, std::size_t most,
              std::vector<Json>* out) {
    std::vector<Json> stored;
    if (!place_list(place, key, most, &stored)) {
        return false;
    }
    std::vector<Fields> entries;
    std::map<int, std::size_t> at;
    for (const Json& element : stored) {
        int id = 0;
        Fields entry;
        if (!place_entry(element, id_key, &id, &entry)) {
            return false;
        }
        const auto found = at.emplace(id, entries.size());
        if (found.second) {
            entries.push_back(std::move(entry));
        } else {
            entries[found.first->second].insert(entry.begin(), entry.end());
        }
    }
    std::transform(entries.begin(), entries.end(), std::back_inserter(*out), object_json);
    return true;
}

bool
place_candidates(const Fields& place, std::vector<Json>* out) {
    std::vector<Json> stored;
    if (!place_list(place, u"candidateStates", 64, &stored)) {
        return false;
    }
    std::set<int> seen;
    for (const Json& element : stored) {
        int id = 0;
        if (!place_id(value_of(element), &id)) {
            return false;
        }
        if (seen.insert(id).second) {
            out->push_back(whole_json(id));
        }
    }
    return true;
}

/* One thing wrong in a place takes all of it. */
void
read_place(const Json& stored, S* system) {
    const Fields place = members_of(stored);
    std::vector<Json> states;
    std::vector<Json> counties;
    std::vector<Json> candidates;
    if (place_entries(place, u"states", u"stid", 64, &states)
        && place_entries(place, u"counties", u"ctid", 512, &counties) && place_candidates(place, &candidates)
        && !(states.empty() && counties.empty() && candidates.empty())) {
        system->place = object_json({{u"states", list_json(states)},
                                     {u"counties", list_json(counties)},
                                     {u"candidateStates", list_json(candidates)}});
    }
}

/* ---- Fields that hang on another ---- */

/* Old versions stored the kind of a key as a number, 0 with no key when there was none. */
void
read_key_type(const Fields& fields, S* system) {
    static const char16_t* const kTypes[] = {u"basic", u"hex", u"rc4", u"scrambler"};
    const Value stored = value_in(fields, u"encKeyType");
    int type = 0;
    system->key_type = text_of(stored);
    if (stored.kind != Kind::String && int_of(stored, &type) && type >= 0 && type < 4) {
        system->key_type = type == 0 && system->key_value.empty() ? Text() : kTypes[type];
    }
}

/* A position counts when both numbers are there and name a place on earth other than 0, 0. */
void
read_position(const Fields& fields, S* system) {
    double& lat = system->site_lat;
    double& lon = system->site_lon;
    const bool has_lat = real_of(value_in(fields, u"siteLat"), &lat);
    const bool has_lon = real_of(value_in(fields, u"siteLon"), &lon);
    system->has_site_pos = has_lat && has_lon && flag_of(value_in(fields, u"hasSitePos")) && std::fabs(lat) <= 90.0
                           && std::fabs(lon) <= 180.0 && !(same_real(lat, 0.0) && same_real(lon, 0.0));
}

/* A record that is no site has none of a site's fields: they are what an older edit left behind. */
void
clear_site(S* system) {
    system->site_name.clear();
    system->site_lat = 0.0;
    system->site_lon = 0.0;
    system->has_site_pos = false;
    system->site_freqs_hz.clear();
    system->avoid_site = false;
}

/* Whether both have the same mode and name the same files: with the frequency what makes a system the one that it is.
   */
bool
same_mode_and_files(const S& a, const S& b) {
    return a.decode_flag == b.decode_flag && a.channel_csv == b.channel_csv && a.group_csv == b.group_csv
           && a.key_csv == b.key_csv && a.key_csv_hex == b.key_csv_hex && a.bandplan_csv == b.bandplan_csv
           && a.source_csv == b.source_csv;
}

template <typename T, T S::* Member>
FieldRow<S>
line(const char16_t* key, FieldRule rule, void (*read)(const Json&, S*) = &read_member<S, T, Member>,
     bool (*knows)(const Text&) = nullptr) {
    return {key, rule, read, &same_member<S, T, Member>, knows};
}

constexpr FieldRule kReceiver = {kReceiverGroup, kNoGroup, false};
constexpr FieldRule kReceiverShown = {kReceiverGroup, kNoGroup, true};
constexpr FieldRule kSite = {kSiteGroup, kNoGroup, false};
constexpr FieldRule kSiteShown = {kSiteGroup, kNoGroup, true};
constexpr FieldRule kKeys = {kKeysGroup, kModeGroup, false};
/* Another frequency, mode or file is no longer the site that was imported: such a field clashes with the site. */
constexpr FieldRule kSiteFile = {kNoGroup, kSiteGroup, false};
/* A receiver takes only some frequencies, modes and bandwidths, a mode only some bandwidths, and a typed option can choose
   either. Two edits that are right alone could make a system that cannot start, or one on another receiver. */
constexpr FieldRule kFrequency = {kNoGroup, kReceiverGroup | kSiteGroup, true};
constexpr FieldRule kHangsOnBoth = {kNoGroup, kReceiverGroup | kModeGroup, false};

} // namespace

void
take(const Json& stored, dsd_session::AirspyInput* out) {
    const Fields settings = members_of(stored);
    for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
        out->settings[i] = optional_text(settings, dsd_session::from_c_text(dsd_session::kAirspyKeys[i]).c_str());
    }
    out->serial_is_text = value_in(settings, u"serial").kind == Kind::String;
    out->gain_mode = dsd_session::lower_ascii(dsd_session::trim(text_of(value_in(settings, u"gain_mode"))));
}

bool
knows_airspy(const Text& member) {
    return std::any_of(std::begin(dsd_session::kAirspyKeys), std::end(dsd_session::kAirspyKeys),
                       [&member](const char* key) { return member == dsd_session::from_c_text(key); });
}

bool
same(const dsd_session::AirspyInput& a, const dsd_session::AirspyInput& b) {
    return a.serial_is_text == b.serial_is_text
           && std::equal(
               std::begin(a.settings), std::end(a.settings), std::begin(b.settings),
               [](const dsd_session::OptionalText& x, const dsd_session::OptionalText& y) { return same(x, y); });
}

const Table<StoredSystem>&
system_table() {
    static const Table<S> table = sorted<S>({
        line<Text, &S::name>(u"name", kShown),
        line<Text, &S::source>(u"sourceType", kReceiverShown),
        line<Text, &S::host>(u"host", kReceiver),
        line<int, &S::port>(u"port", kReceiverShown, &read_port),
        line<Text, &S::file_path>(u"filePath", kReceiver),
        line<dsd_session::AirspyInput, &S::airspy>(
            u"airspy", kReceiver, &read_member<S, dsd_session::AirspyInput, &S::airspy>, &knows_airspy),
        line<Text, &S::rtl_serial>(u"rtlSerial", kReceiver),
        line<int, &S::bias_tee>(u"biasTee", kReceiverShown, &read_bias_tee),
        line<Text, &S::ppm>(u"ppm", kReceiver),
        line<Text, &S::freq_mhz>(u"freqMhz", kFrequency),
        line<Text, &S::decode_flag>(u"decodeFlag", {kModeGroup, kReceiverGroup | kKeysGroup | kSiteGroup, false},
                                    &read_decode_flag),
        {u"radioSettings", {kModeGroup, kReceiverGroup | kKeysGroup, false}, &read_radio, &same_radio, &knows_radio},
        line<bool, &S::trunking>(u"trunking", kShown),
        line<int, &S::gain_db>(u"gainDb", kShown, &read_gain),
        line<int, &S::bandwidth_khz>(u"bandwidthKhz", kHangsOnBoth),
        line<Text, &S::hangtime>(u"hangtime", kShown),
        line<Text, &S::extra_args>(u"extraArgs", kHangsOnBoth),
        line<Text, &S::channel_csv>(u"chanCsvPath", kSiteFile),
        line<Text, &S::group_csv>(u"groupCsvPath", kSiteFile),
        line<Text, &S::bandplan_csv>(u"p25BandplanCsvPath", kSiteFile),
        line<Text, &S::source_csv>(u"srcCsvPath", kSiteFile),
        {u"dmrChannels", kAlone, &read_dmr_channels, &same_member<S, std::vector<DmrChannel>, &S::dmr_channels>,
         nullptr},
        line<Text, &S::key_type>(u"encKeyType", kKeys),
        line<Text, &S::key_value>(u"encKeyValue", kKeys),
        follows<S>(u"encKeyConfigured", kKeys),
        line<int, &S::force_key>(u"encForceKey", kKeys),
        line<Text, &S::profile_uid>(u"decryptionProfileUid", kKeys),
        line<Text, &S::key_csv>(u"keyCsvPath", {kKeysGroup, kModeGroup | kSiteGroup, false}),
        line<bool, &S::key_csv_hex>(u"keyCsvHex", {kKeysGroup, kModeGroup | kSiteGroup, true}),
        line<int, &S::rr_sid>(u"rrSid", kSite),
        line<int, &S::rr_site_id>(u"rrSiteId", kSite),
        line<Text, &S::site_name>(u"siteName", kSiteShown),
        line<double, &S::site_lat>(u"siteLat", kSite, &read_nothing<S>),
        line<double, &S::site_lon>(u"siteLon", kSite, &read_nothing<S>),
        line<bool, &S::has_site_pos>(u"hasSitePos", kSite, &read_nothing<S>),
        line<std::vector<std::int64_t>, &S::site_freqs_hz>(u"rrSiteFreqsHz", kSite, &read_site_freqs),
        line<bool, &S::avoid_site>(u"avoidSite", kSiteShown),
        line<Json, &S::place>(u"place", kSite, &read_place, &knows_place),
        line<bool, &S::remember_talkgroups>(u"rememberTalkgroups", kShown),
        line<std::int64_t, &S::last_heard>(u"lastHeard", kAlone),
    });
    return table;
}

StoredSystem
read_system(const Fields& fields) {
    StoredSystem system;
    system.radio.given = true;
    system.radio.is_map = true;
    read_fields(system_table(), fields, &system);
    read_key_type(fields, &system);
    read_position(fields, &system);
    if (!system.is_site()) {
        clear_site(&system);
    }
    return system;
}

bool
tuning_change_ends_site(const Fields& opened, const Fields& draft) {
    Fields next = opened;
    for (const auto& field : draft) {
        next[field.first] = field.second;
    }
    const StoredSystem was = read_system(opened);
    const StoredSystem is = read_system(next);
    if (!same_mode_and_files(was, is)) {
        return true;
    }
    const std::uint32_t from = dsd_session::freq_hz(was.freq_mhz);
    const std::uint32_t to = dsd_session::freq_hz(is.freq_mhz);
    if (is.freq_mhz == was.freq_mhz || (from != 0U && from == to)) {
        return false;
    }
    StoredSystem site;
    const auto freqs = opened.find(u"rrSiteFreqsHz");
    if (freqs != opened.end()) {
        read_site_freqs(freqs->second, &site);
    }
    return from == 0U || !std::binary_search(site.site_freqs_hz.begin(), site.site_freqs_hz.end(), std::int64_t{to});
}

dsd_session::SystemInput
system_input(const StoredSystem& system) {
    dsd_session::SystemInput out;
    out.tuner.source = system.source;
    out.tuner.source_is_text = true;
    out.tuner.host = system.host;
    out.tuner.port.valid = system.port >= 1 && system.port <= 65535;
    out.tuner.port.number = system.port;
    out.tuner.rtl_serial = system.rtl_serial;
    out.tuner.airspy = system.airspy;
    out.tuner.gain_db = {true, system.gain_db};
    out.tuner.bandwidth_khz = {true, system.bandwidth_khz};
    out.tuner.bias_tee.number = {true, system.bias_tee};
    out.tuner.ppm = system.ppm;
    out.tuner.freq_mhz = system.freq_mhz;
    out.name = system.name;
    out.file_path = system.file_path;
    out.hangtime = system.hangtime;
    out.extra_args = system.extra_args;
    out.decode_flag = {true, system.decode_flag};
    out.trunking = system.trunking;
    out.channel_csv = system.channel_csv;
    out.group_csv = system.group_csv;
    out.key_csv = system.key_csv;
    out.key_csv_hex = system.key_csv_hex;
    out.bandplan_csv = system.bandplan_csv;
    out.source_csv = system.source_csv;
    out.key_type = system.key_type;
    out.key_value = system.key_value;
    out.force_key = {true, system.force_key};
    out.radio = system.radio;
    return out;
}

void
settle_system(const Fields& before, const Fields& draft, Fields* row) {
    const auto drafted = [&draft](const char16_t* key) { return draft.count(key) != 0; };
    const auto clear_orphans = [row](const Fields& except) {
        overwrite_unless(except, row, u"siteName", text_json(Text()));
        overwrite_unless(except, row, u"siteLat", whole_json(0));
        overwrite_unless(except, row, u"siteLon", whole_json(0));
        overwrite_unless(except, row, u"hasSitePos", flag_json(false));
        overwrite_unless(except, row, u"rrSiteFreqsHz", list_json({}));
        overwrite_unless(except, row, u"avoidSite", flag_json(false));
    };
    const StoredSystem was = read_system(before);

    /* Not of the radio settings: a start refuses a setting that nobody knows, and new ones are to end that. */
    keep_unknown(before, draft, u"airspy", &knows_airspy, row);
    keep_unknown(before, draft, u"place", &knows_place, row);

    /* A mode chosen without radio settings ends those that were confirmed for the mode before. */
    const Text mode = text_of(value_in(draft, u"decodeFlag"));
    if (drafted(u"decodeFlag") && !drafted(u"radioSettings") && mode != was.decode_flag
        && mode != text_of(value_in(before, u"decodeFlag")) && row->count(u"radioSettings") != 0) {
        Fields radio = members_of(row->find(u"radioSettings")->second);
        radio.erase(u"decodeFlag");
        radio.erase(u"modulation");
        overwrite(row, u"radioSettings", object_json(radio));
    }

    /* A kind of key stored as a number means what it meant before the value next to it changed. */
    if (value_in(*row, u"encKeyType").kind != Kind::String) {
        overwrite_unless(draft, row, u"encKeyType", text_json(was.key_type));
    }

    if (!was.is_site()) {
        clear_orphans(draft);
    }
    /* The half of a position that an edit leaves alone is what it read as, even where nothing was stored. A new record has
       both halves or no position. */
    if (!before.empty() && (drafted(u"siteLat") || drafted(u"siteLon") || drafted(u"hasSitePos"))) {
        if (!drafted(u"siteLat")) {
            (*row)[u"siteLat"] = real_json(was.site_lat);
        }
        if (!drafted(u"siteLon")) {
            (*row)[u"siteLon"] = real_json(was.site_lon);
        }
        overwrite_unless(draft, row, u"hasSitePos", flag_json(was.has_site_pos));
    }

    const StoredSystem now = read_system(*row);
    if (!now.is_site()) {
        clear_orphans(Fields());
    }
    overwrite(row, u"hasSitePos", flag_json(now.has_site_pos));
    overwrite(row, u"encKeyConfigured", flag_json(!now.key_type.empty()));
}

} // namespace dsd_library
