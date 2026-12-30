// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstdint>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "record_table.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using L = StoredScanList;
using E = StoredScanEntry;

/* ---- Entries ---- */

template <typename T, T E::* Member>
FieldRow<E>
entry_line(const char16_t* key) {
    return {key, kAlone, &read_member<E, T, Member>, &same_member<E, T, Member>, nullptr};
}

const Table<E>&
entry_table() {
    static const Table<E> table = sorted<E>({
        entry_line<Text, &E::uid>(u"uid"),
        entry_line<Text, &E::kind>(u"kind"),
        entry_line<Text, &E::system_uid>(u"systemUid"),
        entry_line<Text, &E::name>(u"name"),
        entry_line<Text, &E::protocol>(u"protocol"),
        entry_line<Text, &E::freq_mhz>(u"freqMhz"),
        entry_line<bool, &E::enabled>(u"enabled"),
        entry_line<OptionalInt, &E::dwell_ms>(u"dwellMs"),
        entry_line<OptionalInt, &E::hold_ms>(u"holdMs"),
        entry_line<OptionalInt, &E::gain_db>(u"gainDb"),
        entry_line<Text, &E::modulation>(u"modulation"),
        entry_line<Text, &E::decryption_mode>(u"decryptionMode"),
        entry_line<Text, &E::profile_uid>(u"decryptionProfileUid"),
    });
    return table;
}

void
read_entries(const Json& stored, L* list) {
    for (const Json& element : elements_of(stored)) {
        E entry;
        entry.unknown = members_of(element);
        read_fields(entry_table(), entry.unknown, &entry);
        for (const FieldRow<E>& row : entry_table()) {
            entry.unknown.erase(row.key);
        }
        list->entries.push_back(std::move(entry));
    }
}

/* Whether the targets come from a file. */
bool
runs_from_file(const Fields& fields) {
    return text_of(value_in(fields, u"targetSource")) == u"csv";
}

/* Puts what nobody knows of an entry that ran before into the new one of the same uid. Only the first new one gets it:
   any other is another target, to which the window gives an id of its own. */
void
keep_unknown_in_entries(const Fields& before, const Fields& draft, Fields* row) {
    const auto field = row->find(u"entries");
    if (field == row->end() || draft.count(u"entries") == 0 || runs_from_file(*row)
        || value_of(field->second).kind != Kind::List) {
        return;
    }
    std::vector<Json> entries = elements_of(field->second);
    if (entries.empty()) {
        return;
    }
    std::map<Text, Fields> old;
    const std::vector<E> ran = read_scan_list(before).entries;
    std::transform(ran.begin(), ran.end(), std::inserter(old, old.end()),
                   [](const E& entry) { return std::make_pair(entry.uid, entry.unknown); });
    old.erase(Text());
    for (Json& entry : entries) {
        Fields members = members_of(entry);
        const auto match = old.find(text_of(value_in(members, u"uid")));
        if (match != old.end()) {
            members.insert(match->second.begin(), match->second.end());
            entry = object_json(members);
            old.erase(match);
        }
    }
    field->second = list_json(entries);
}

/* ---- The list ---- */

void
read_source(const Json& stored, L* list) {
    const Value value = value_of(stored);
    list->source = text_of(value);
    list->source_is_text = value.kind == Kind::String;
}

bool
same_source(const L& a, const L& b) {
    return a.source == b.source && a.source_is_text == b.source_is_text;
}

/* Two questions that can differ: whether the port rule takes it, and the number it is written with. */
void
read_port(const Json& stored, L* list) {
    const Value value = value_of(stored);
    const OptionalInt number = optional_int(value);
    list->port.number = number.valid ? number.value : 0;
    int port = 0;
    if (value.kind == Kind::String && only_digits(value.text)) {
        (void)dsd_session::parse_int(dsd_session::trim(value.text), &port);
    } else if (value.kind == Kind::Whole) {
        port = list->port.number;
    }
    list->port.valid = port >= 1 && port <= 65535;
}

bool
same_port(const L& a, const L& b) {
    return a.port.valid == b.port.valid && a.port.number == b.port.number;
}

void
read_bias_tee(const Json& stored, L* list) {
    const Value value = value_of(stored);
    list->bias_tee.is_bool = value.kind == Kind::Flag;
    list->bias_tee.on = value.flag;
    list->bias_tee.number = optional_int(value);
    list->bias_text = text_of(value);
}

bool
same_bias_tee(const L& a, const L& b) {
    return a.bias_text == b.bias_text && a.bias_tee.is_bool == b.bias_tee.is_bool
           && same(a.bias_tee.number, b.bias_tee.number);
}

template <typename T, T L::* Member>
FieldRow<L>
line(const char16_t* key, FieldRule rule, bool (*knows)(const Text&) = nullptr) {
    return {key, rule, &read_member<L, T, Member>, &same_member<L, T, Member>, knows};
}

constexpr FieldRule kReceiver = {kReceiverGroup, kNoGroup, false};
constexpr FieldRule kReceiverShown = {kReceiverGroup, kNoGroup, true};
constexpr FieldRule kTargets = {kTargetsGroup, kNoGroup, false};

} // namespace

void
take(const Json& stored, StoredNumber* out) {
    const Value value = value_of(stored);
    out->number = optional_int(value);
    out->text = text_of(value);
}

void
take(const Json& stored, OptionalInt* out) {
    *out = OptionalInt();
    out->valid = dsd_session::parse_int(text_of(value_of(stored)), &out->value);
}

bool
same(const StoredScanEntry& a, const StoredScanEntry& b) {
    return a.unknown == b.unknown
           && std::all_of(entry_table().begin(), entry_table().end(),
                          [&a, &b](const FieldRow<E>& row) { return row.same(a, b); });
}

const Table<StoredScanList>&
scan_list_table() {
    static const Table<L> table = sorted<L>({
        line<Text, &L::name>(u"name", kShown),
        {u"sourceType", kReceiverShown, &read_source, &same_source, nullptr},
        line<Text, &L::host>(u"host", kReceiver),
        {u"port", kReceiverShown, &read_port, &same_port, nullptr},
        line<dsd_session::AirspyInput, &L::airspy>(u"airspy", kReceiver, &knows_airspy),
        line<Text, &L::rtl_serial>(u"rtlSerial", kReceiver),
        {u"biasTee", kReceiverShown, &read_bias_tee, &same_bias_tee, nullptr},
        line<Text, &L::ppm>(u"ppm", kReceiver),
        line<StoredNumber, &L::gain_db>(u"gainDb", kShown),
        line<StoredNumber, &L::bandwidth_khz>(u"bandwidthKhz", kAlone),
        line<bool, &L::voice_only>(u"voiceOnly", kShown),
        line<bool, &L::skip_silent>(u"skipSilent", kShown),
        line<StoredNumber, &L::dwell_ms>(u"defaultDwellMs", kAlone),
        line<StoredNumber, &L::hold_ms>(u"defaultHoldMs", kAlone),
        line<Text, &L::group_csv>(u"groupCsvPath", kAlone),
        line<Text, &L::source_csv>(u"srcCsvPath", kAlone),
        line<std::int64_t, &L::last_heard>(u"lastHeard", kAlone),
        line<bool, &L::is_draft>(u"isDraft", kTargets),
        line<Text, &L::target_source>(u"targetSource", kTargets),
        line<Text, &L::targets_csv>(u"targetsCsvPath", kTargets),
        {u"entries", kTargets, &read_nothing<L>, &same_member<L, std::vector<E>, &L::entries>, nullptr},
    });
    return table;
}

StoredScanList
read_scan_list(const Fields& fields) {
    StoredScanList list;
    read_fields(scan_list_table(), fields, &list);
    const auto entries = fields.find(u"entries");
    if (!runs_from_file(fields)) {
        list.targets_csv.clear();
        if (entries != fields.end()) {
            read_entries(entries->second, &list);
        }
    }
    return list;
}

dsd_session::ScanListInput
scan_list_input(const StoredScanList& list) {
    dsd_session::ScanListInput out;
    out.tuner.source = list.source;
    out.tuner.source_is_text = list.source_is_text;
    out.tuner.host = list.host;
    out.tuner.port = list.port;
    out.tuner.rtl_serial = list.rtl_serial;
    out.tuner.airspy = list.airspy;
    out.tuner.gain_db = list.gain_db.number;
    out.tuner.bandwidth_khz = list.bandwidth_khz.number;
    out.tuner.bias_tee = list.bias_tee;
    out.tuner.ppm = list.ppm;
    out.group_csv = list.group_csv;
    out.source_csv = list.source_csv;
    out.gain_text = list.gain_db.text;
    out.bandwidth_text = list.bandwidth_khz.text;
    out.bias_text = list.bias_text;
    out.dwell_ms = list.dwell_ms.number;
    out.hold_ms = list.hold_ms.number;
    out.dwell_text = list.dwell_ms.text;
    out.hold_text = list.hold_ms.text;
    out.voice_only = list.voice_only;
    out.skip_silent = list.skip_silent;
    return out;
}

void
settle_scan_list(const Fields& before, const Fields& draft, Fields* row) {
    keep_unknown(before, draft, u"airspy", &knows_airspy, row);
    keep_unknown_in_entries(before, draft, row);
    /* What @p source does not run from goes, unless @p except has it anew. The window always writes both fields. */
    const auto clear_unused = [row](const Fields& source, const Fields& except) {
        const bool csv = runs_from_file(source);
        const Text key = csv ? u"entries" : u"targetsCsvPath";
        if (except.count(key) == 0) {
            (*row)[key] = csv ? list_json({}) : text_json(Text());
        }
    };
    clear_unused(before, draft);
    clear_unused(*row, Fields());
}

} // namespace dsd_library
