// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/opts.h>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "record_table.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using P = StoredSettings;
using dsd_session::AppReceiver;
using dsd_session::MessageId;

/* ---- Single settings ---- */

/* true or false, also as a text, or 1 or 0. Anything else, "off" included, is the default. */
template <bool P::* Member>
void
read_switch(const Json& stored, P* settings) {
    const Text text = dsd_session::lower_ascii(dsd_session::trim(text_of(value_of(stored))));
    if (text == u"true" || text == u"1") {
        settings->*Member = true;
    } else if (text == u"false" || text == u"0") {
        settings->*Member = false;
    }
}

void
read_hangtime(const Json& stored, P* settings) {
    double seconds = 0.0;
    if (real_of(value_of(stored), &seconds)) {
        settings->hangtime_sec = std::round(std::min(std::max(seconds, 0.0), 30.0) * 10.0) / 10.0;
    }
}

void
read_gain(const Json& stored, P* settings) {
    take(stored, &settings->gain_db);
    settings->gain_db = std::min(std::max(settings->gain_db, 0), 49);
}

void
read_recording_limit(const Json& stored, P* settings) {
    int limit = 0;
    if (int_of(value_of(stored), &limit)
        && (limit == 0 || limit == 250 || limit == 500 || limit == 1000 || limit == 2000 || limit == 5000)) {
        settings->recording_limit_mb = limit;
    }
}

template <int P::* Member, int Most>
void
read_milliseconds(const Json& stored, P* settings) {
    int value = 0;
    if (int_of(value_of(stored), &value) && value >= 0 && value <= Most) {
        settings->*Member = value;
    }
}

void
read_squelch(const Json& stored, P* settings) {
    const Value value = value_of(stored);
    if (value.kind == Kind::String && dsd_session::squelch_default_valid(value.text)) {
        settings->squelch = value.text;
    }
}

/* ---- What was last started, and the pins ---- */

/* A list of ids, or one alone. */
void
read_companions(const Json& stored, P* settings) {
    std::vector<Json> ids = elements_of(stored);
    if (value_of(stored).kind == Kind::String) {
        ids.push_back(stored);
    }
    for (const Json& id : ids) {
        const Text uid = text_of(value_of(id));
        if (!uid.empty()) {
            settings->last_started_companions.push_back(uid);
        }
    }
}

/* The text @p member of an object; empty for a value that is no text. */
Text
member_text(const Fields& object, const char16_t* member) {
    return value_in(object, member).text;
}

/* Whether @p stored is a shortcut, in @p pin. */
bool
read_pin(const Json& stored, StoredPin* pin) {
    const Fields object = members_of(stored);
    const Text uid = member_text(object, u"uid");
    pin->kind = member_text(object, u"kind");
    pin->uid.clear();
    if (pin->kind == u"system" || pin->kind == u"site") {
        pin->uid = canonical_uuid(uid);
        return !pin->uid.empty();
    }
    if (pin->kind == u"scan") {
        pin->uid = uid;
        return !uid.empty() && uid.size() <= 128;
    }
    return pin->kind == u"search" || pin->kind == u"explore";
}

/* Stored as a text that holds a list. The first of them count, each once. */
void
read_pinned(const Json& stored, P* settings) {
    const std::string text = dsd_session::c_text(value_of(stored).text);
    std::vector<Json> elements;
    (void)parse_list(text.data(), text.size(), &elements);
    for (const Json& element : elements) {
        StoredPin pin;
        if (settings->pinned.size() < kMostPins && read_pin(element, &pin)
            && std::none_of(settings->pinned.begin(), settings->pinned.end(),
                            [&pin](const StoredPin& p) { return p.kind == pin.kind && p.uid == pin.uid; })) {
            settings->pinned.push_back(pin);
        }
    }
}

/* ---- The app receiver ---- */

bool
receiver_kind_known(const Text& kind) {
    return kind.empty() || kind == u"usb" || kind == u"airspy" || kind == u"rtltcp";
}

/* Whether @p host names a server. */
bool
host_valid(const Text& host) {
    return dsd_session::endpoint_error(host, {true, 1}) == MessageId::None;
}

/* Whether @p stored are settings of an Airspy, each a text, that the engine takes. */
bool
airspy_valid(const Json& stored) {
    const Fields settings = members_of(stored);
    dsd_session::AirspyInput airspy;
    take(stored, &airspy);
    return value_of(stored).kind == Kind::Object
           && std::all_of(settings.begin(), settings.end(),
                          [](const Fields::value_type& s) { return value_of(s.second).kind == Kind::String; })
           && dsd_session::airspy_error(airspy) == MessageId::None;
}

/* Whether field @p key of a stored choice passes its rule. */
bool
choice_field_valid(const Text& key, const Json& stored) {
    const Value value = value_of(stored);
    if (key == u"airspy") {
        return airspy_valid(stored);
    }
    if (key == u"port") {
        return value.kind == Kind::Whole && value.whole >= 1 && value.whole <= 65535;
    }
    if (value.kind != Kind::String) {
        return false;
    }
    if (key == u"kind") {
        return receiver_kind_known(value.text);
    }
    return key == u"host" ? host_valid(value.text) : value.text.empty() || dsd_session::rtl_serial_valid(value.text);
}

/* The fields that pass their rule of the choice in the text @p stored. @p damaged says whether anything is wrong with it:
   no object, no kind, or a field that does not pass. */
Fields
sound_choice(const Json& stored, bool* damaged) {
    const std::string text = dsd_session::c_text(value_of(stored).text);
    Fields choice;
    Fields sound;
    *damaged = !parse_object(text.data(), text.size(), &choice) || choice.count(u"kind") == 0;
    for (const char16_t* key : {u"kind", u"rtlSerial", u"host", u"port", u"airspy"}) {
        const auto field = choice.find(key);
        if (field == choice.end()) {
            continue;
        }
        if (choice_field_valid(field->first, field->second)) {
            sound.insert(*field);
        } else {
            *damaged = true;
        }
    }
    return sound;
}

/* Stored as a text that holds an object. A field that breaks its rule damages the choice and keeps its default. */
void
read_receiver(const Json& stored, P* settings) {
    AppReceiver& receiver = settings->receiver;
    const Fields choice = sound_choice(stored, &receiver.damaged);
    receiver.kind = value_in(choice, u"kind").text;
    receiver.rtl_serial = value_in(choice, u"rtlSerial").text;
    receiver.host = dsd_session::trim(value_in(choice, u"host").text);
    (void)int_of(value_in(choice, u"port"), &receiver.port);
    const auto airspy = choice.find(u"airspy");
    if (airspy != choice.end()) {
        take(airspy->second, &receiver.airspy);
    }
    /* In the engine's spelling, but for the serial. */
    for (std::size_t i = 1; i < dsd_session::kAirspyKeyCount; ++i) {
        dsd_session::OptionalText& setting = receiver.airspy.settings[i];
        if (setting.present) {
            setting.text =
                dsd_session::airspy_value(dsd_session::from_c_text(dsd_session::kAirspyKeys[i]), setting.text);
        }
    }
    /* An rtl_tcp server needs its host; what the other kinds leave out has a default. */
    receiver.damaged = receiver.damaged || (receiver.kind == u"rtltcp" && receiver.host.empty());
}

bool
same_receiver(const P& a, const P& b) {
    const AppReceiver& x = a.receiver;
    const AppReceiver& y = b.receiver;
    return x.damaged == y.damaged && x.kind == y.kind && x.rtl_serial == y.rtl_serial && x.host == y.host
           && x.port == y.port && same(x.airspy, y.airspy);
}

/* ---- Explore and Signal search ---- */

template <StoredTuner P::* Tuner>
void
read_tuner_source(const Json& stored, P* settings) {
    const Text source = text_of(value_of(stored));
    if (receiver_kind_known(source)) {
        (settings->*Tuner).source = source;
    }
}

template <StoredTuner P::* Tuner>
void
read_tuner_host(const Json& stored, P* settings) {
    take(stored, &(settings->*Tuner).host);
}

template <StoredTuner P::* Tuner>
void
read_tuner_port(const Json& stored, P* settings) {
    int port = 0;
    if (int_of(value_of(stored), &port) && port >= 1 && port <= 65535) {
        (settings->*Tuner).port = port;
    }
}

/* The three lines of a tuner: @p source, @p host and @p port are its keys. */
template <StoredTuner P::* Tuner>
Table<P>
tuner_lines(const char16_t* source, const char16_t* host, const char16_t* port, unsigned group) {
    const FieldRule rule = {group, kNoGroup, true};
    return {
        {source, rule, &read_tuner_source<Tuner>,
         [](const P& a, const P& b) { return (a.*Tuner).source == (b.*Tuner).source; }, nullptr},
        {host,
         {group, kNoGroup, false},
         &read_tuner_host<Tuner>,
         [](const P& a, const P& b) { return (a.*Tuner).host == (b.*Tuner).host; },
         nullptr},
        {port, rule, &read_tuner_port<Tuner>, [](const P& a, const P& b) { return (a.*Tuner).port == (b.*Tuner).port; },
         nullptr},
    };
}

template <typename T, T P::* Member>
FieldRow<P>
line(const char16_t* key, FieldRule rule, void (*read)(const Json&, P*) = &read_member<P, T, Member>) {
    return {key, rule, read, &same_member<P, T, Member>, nullptr};
}

template <bool P::* Member>
FieldRow<P>
switch_line(const char16_t* key, FieldRule rule = kShown) {
    return line<bool, Member>(key, rule, &read_switch<Member>);
}

constexpr FieldRule kReceiver = {kReceiverGroup, kNoGroup, false};
constexpr FieldRule kLastStarted = {kLastStartedGroup, kNoGroup, false};

/* The companions belong to the scan they were started with: those of another session go, unless the draft has its own. */
void
forget_companions(const Fields& before, const Fields& draft, Fields* row) {
    const Text key = u"listen/lastStartedCompanions";
    const auto stored = row->find(key);
    if (stored == row->end() || draft.count(key) != 0) {
        return;
    }
    for (const char16_t* const part : {u"listen/lastStartedKind", u"listen/lastStartedUid"}) {
        if (text_of(value_in(before, part)) != text_of(value_in(*row, part))) {
            stored->second = list_json({});
        }
    }
}

} // namespace

const Table<StoredSettings>&
settings_table() {
    static const Table<P> table = [] {
        Table<P> lines = {
            line<Text, &P::last_started_kind>(u"listen/lastStartedKind", kLastStarted),
            line<Text, &P::last_started_uid>(u"listen/lastStartedUid", kLastStarted),
            line<std::vector<Text>, &P::last_started_companions>(u"listen/lastStartedCompanions", kLastStarted,
                                                                 &read_companions),
            line<std::vector<StoredPin>, &P::pinned>(u"listen/pinned", kAlone, &read_pinned),
            switch_line<&P::skip_encrypted>(u"decode/skipEncrypted"),
            switch_line<&P::persist_lockouts>(u"decode/persistTgLockouts"),
            line<double, &P::hangtime_sec>(u"decode/hangtimeSec", kShown, &read_hangtime),
            switch_line<&P::auto_ppm>(u"decode/autoPpm"),
            switch_line<&P::relaxed_crc>(u"decode/relaxedCrc"),
            line<Text, &P::extra_args>(u"decode/extraArgs", kAlone),
            line<int, &P::gain_db>(u"tuner/gainDb", kShown, &read_gain),
            line<int, &P::ppm>(u"tuner/ppm", kReceiver),
            line<int, &P::bandwidth_khz>(u"tuner/bandwidthKhz", kAlone),
            switch_line<&P::bias_tee>(u"tuner/biasTee", {kReceiverGroup, kNoGroup, true}),
            line<Text, &P::squelch>(u"radio/squelch", kAlone, &read_squelch),
            {u"receiver/choice", kReceiver, &read_receiver, &same_receiver, nullptr},
            line<Text, &P::rr_username>(u"rr/username", kAlone),
            line<Text, &P::rr_app_key>(u"rr/appKey", kAlone),
            line<Text, &P::explore_freq_mhz>(u"explore/freqMhz", {kExploreGroup, kNoGroup, true}),
            line<Json, &P::search_ranges>(u"search/ranges", kAlone),
            switch_line<&P::record_calls>(u"recording/recordCalls"),
            switch_line<&P::record_unknown_only>(u"recording/recordUnknownOnly"),
            line<int, &P::recording_limit_mb>(u"recording/limitMb", kAlone, &read_recording_limit),
            line<int, &P::analog_max_gap_ms>(
                u"recording/analogMaxGapMs", kAlone,
                &read_milliseconds<&P::analog_max_gap_ms, DSD_ANALOG_RECORD_MAX_GAP_MAX_MS>),
            line<int, &P::analog_preroll_ms>(
                u"recording/analogPrerollMs", kAlone,
                &read_milliseconds<&P::analog_preroll_ms, DSD_ANALOG_RECORD_PREROLL_MAX_MS>),
        };
        for (const auto& tuner :
             {tuner_lines<&P::explore>(u"explore/sourceType", u"explore/host", u"explore/port", kExploreGroup),
              tuner_lines<&P::search>(u"search/sourceType", u"search/host", u"search/port", kSearchGroup)}) {
            lines.insert(lines.end(), tuner.begin(), tuner.end());
        }
        return sorted(lines);
    }();
    return table;
}

StoredSettings
read_settings(const Fields& fields) {
    StoredSettings settings;
    read_fields(settings_table(), fields, &settings);
    return settings;
}

bool
has_recording_limit(const Fields& fields) {
    const auto stored = fields.find(u"recording/limitMb");
    StoredSettings settings;
    settings.recording_limit_mb = -1;
    if (stored != fields.end()) {
        read_recording_limit(stored->second, &settings);
    }
    return settings.recording_limit_mb != -1;
}

void
settle_settings(const Fields& before, const Fields& draft, Fields* row) {
    forget_companions(before, draft, row);
    const Text key = u"receiver/choice";
    const auto drafted = draft.find(key);
    const auto stored = before.find(key);
    if (drafted == draft.end()) {
        return;
    }
    StoredSettings read;
    read_receiver(drafted->second, &read);
    const AppReceiver& receiver = read.receiver;
    if (receiver.damaged) {
        return;
    }
    bool ignored = false;
    Fields choice = stored == before.end() ? Fields() : sound_choice(stored->second, &ignored);
    choice[u"kind"] = text_json(receiver.kind);
    if (receiver.kind == u"usb") {
        choice[u"rtlSerial"] = text_json(receiver.rtl_serial);
    } else if (receiver.kind == u"rtltcp") {
        choice[u"host"] = text_json(receiver.host);
        choice[u"port"] = whole_json(receiver.port);
    } else if (receiver.kind == u"airspy") {
        Fields airspy;
        for (std::size_t i = 0; i < dsd_session::kAirspyKeyCount; ++i) {
            if (receiver.airspy.settings[i].present) {
                airspy[dsd_session::from_c_text(dsd_session::kAirspyKeys[i])] =
                    text_json(receiver.airspy.settings[i].text);
            }
        }
        choice[u"airspy"] = object_json(airspy);
    }
    const Json text = object_json(choice);
    (*row)[key] = text_json(dsd_session::from_c_text(std::string(text.begin(), text.end())));
}

} // namespace dsd_library
