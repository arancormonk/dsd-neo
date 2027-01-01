// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What a start takes from the library (start_plan.h). */

#include "start_plan.h"

#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/stored_record.h>
#include <string>
#include <vector>

namespace dsd_library {

namespace {

using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::SessionArgsError;
using dsd_session::StartPrefs;

/* Each of the shared settings under the name that a start has for it. */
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
profile_message(ProfileRefusal refusal) {
    switch (refusal) {
        case ProfileRefusal::None: break;
        case ProfileRefusal::Missing: return {MessageId::ProfileMissing, {}};
        case ProfileRefusal::SaveAgain: return {MessageId::ProfileSaveAgain, {}};
        case ProfileRefusal::KeyFile: return {MessageId::ProfileKeyFile, {}};
    }
    return {};
}

bool
is_whole(const Library& library, Store store) {
    return library.state(store) == StoredRows::State::Whole;
}

} // namespace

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
    return profile_message(refused);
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

} // namespace dsd_library
