// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What a start takes from the library (start_plan.h). */

#include "start_plan.h"

#include <algorithm>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/app_control/stored_record.h>
#include <memory>
#include <string>
#include <vector>

namespace dsd_library {

namespace {

using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::SessionArgsError;
using dsd_session::StartPrefs;

bool
is_whole(const Library& library, Store store) {
    return library.state(store) == StoredRows::State::Whole;
}

} // namespace

StartPrefs
start_prefs(const StoredSettings& settings) {
    StartPrefs prefs;
    prefs.gain_db = settings.gain_db;
    prefs.ppm = settings.ppm;
    prefs.bandwidth_khz = settings.bandwidth_khz;
    prefs.bias_tee = settings.bias_tee;
    prefs.skip_encrypted = settings.skip_encrypted;
    prefs.persist_lockouts = settings.persist_lockouts;
    prefs.auto_ppm = settings.auto_ppm;
    prefs.relaxed_crc = settings.relaxed_crc;
    prefs.hangtime_sec = settings.hangtime_sec;
    prefs.extra_args = settings.extra_args;
    prefs.squelch_default = settings.squelch;
    prefs.record_calls = settings.record_calls;
    prefs.record_unknown_only = settings.record_unknown_only;
    prefs.analog_max_gap_ms = settings.analog_max_gap_ms;
    prefs.analog_preroll_ms = settings.analog_preroll_ms;
    prefs.app_receiver = settings.receiver;
    prefs.library_start = true;
    prefs.host_options_apart = true;
    return prefs;
}

Message
plan_start(const Library& library, const Row& row, StartPlan* plan) {
    if (!is_whole(library, Store::Systems) || !is_whole(library, Store::Settings)) {
        return {MessageId::LibraryStartUnreadable, {}};
    }
    const StoredSystem stored = read_system(row.fields);
    if (stored.avoid_site) {
        return {MessageId::SiteAvoided, {stored.name}};
    }
    plan->system = system_input(stored);
    plan->channels = stored.dmr_channels;
    plan->prefs = start_prefs(read_settings(library.rows(Store::Settings).front().fields));
    const dsd_session::Refusal refusal = dsd_session::preflight(plan->system, plan->prefs);
    if (refusal.error != SessionArgsError::None || stored.profile_uid.empty()) {
        return dsd_session::refusal_message(refusal);
    }
    if (!is_whole(library, Store::Profiles)) {
        return {MessageId::LibraryStartUnreadable, {}};
    }
    const ProfileRefusal refused = use_profile(library.rows(Store::Profiles), stored.profile_uid, &plan->system);
    if (refused == ProfileRefusal::None) {
        plan->profile = library.find(Store::Profiles, stored.profile_uid);
    }
    return profile_refused(refused);
}

Message
plan_arguments(const StartPlan& plan, std::vector<Text>* args) {
    dsd_session::StartArgs built =
        dsd_session::build_start(plan.system, plan.prefs); /* without arguments when it is refused */
    dsd_session::erase_args(args);
    args->swap(built.args);
    if (built.refusal.error == SessionArgsError::ExtraStructure) {
        return dsd_session::structure_message(built.fault, plan.system.name);
    }
    return dsd_session::refusal_message(built.refusal);
}

Message
start_refusal(const Library& library, const Row& row) {
    StartPlan plan;
    Message refusal = plan_start(library, row, &plan);
    if (refusal.id == MessageId::None) {
        std::vector<Text> args;
        refusal = plan_arguments(plan, &args);
        dsd_session::erase_args(&args);
    }
    return refusal;
}

Message
scan_note_message(const dsd_session::ScanNote& note) {
    if (!note.name.present) {
        return note.message;
    }
    const Text sentence = dsd_session::message_text(dsd_session::message_source(note.message.id), note.message.args);
    return {MessageId::ScanEntryRefused, {note.name.text, sentence}};
}

ScanStart::ScanStart() = default;
ScanStart::~ScanStart() = default;

Message
plan_scan_start(const Library& library, const Row& row, ScanStart* start) {
    if (!is_whole(library, Store::ScanLists) || !is_whole(library, Store::Settings)) {
        return {MessageId::LibraryStartUnreadable, {}};
    }
    start->prefs = start_prefs(read_settings(library.rows(Store::Settings).front().fields));
    const StoredScanList list = read_scan_list(row.fields);
    const bool names_systems = std::any_of(list.entries.begin(), list.entries.end(), [](const StoredScanEntry& entry) {
        return entry.enabled && entry.kind == u"system";
    });
    if (names_systems && !is_whole(library, Store::Systems)) {
        return {MessageId::LibraryStartUnreadable, {}};
    }
    start->plan.reset(new ScanPlan(
        plan_scan(list, row.uid, library.rows(Store::Systems), library.rows(Store::Profiles), start->prefs)));
    const ScanPlan& plan = *start->plan;
    const bool asks_profiles = plan.refusal.message.id == MessageId::ProfileMissing
                               || std::any_of(plan.used.begin(), plan.used.end(),
                                              [](const UsedRecord& used) { return used.store == Store::Profiles; });
    if (asks_profiles && !is_whole(library, Store::Profiles)) {
        return {MessageId::LibraryStartUnreadable, {}};
    }
    return scan_note_message(plan.refusal);
}

Message
scan_arguments(const ScanStart& start, const Text& targets, std::vector<Text>* args) {
    const ScanPlan& plan = *start.plan;
    dsd_session::ScanArgs built =
        dsd_session::build_scan(plan.list, {{targets}, plan.first_freq_mhz, plan.tetra}, start.prefs);
    dsd_session::erase_args(args);
    args->swap(built.args);
    return built.refusal;
}

Message
scan_start_refusal(const Library& library, const Row& row) {
    ScanStart start;
    Message refusal = plan_scan_start(library, row, &start);
    if (refusal.id == MessageId::None) {
        std::vector<Text> args;
        refusal = scan_arguments(start, start.plan->file_stem + u".csv", &args);
        dsd_session::erase_args(&args);
    }
    return refusal;
}

} // namespace dsd_library
