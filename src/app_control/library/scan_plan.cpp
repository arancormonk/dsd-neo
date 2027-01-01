// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/scan_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_plan.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/session_scan_targets.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/app_control/trunk_scan_validate.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/path_policy.h>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"

namespace dsd_library {

namespace {

using dsd_session::EntryDecryption;
using dsd_session::Message;
using dsd_session::MessageId;
using dsd_session::ScanEntryInput;
using dsd_session::ScanEntryKind;
using dsd_session::ScanNote;
using dsd_session::ScanProtocol;
using dsd_session::SystemInput;

/* A file is named in the list's own file, which lies in another folder, so a path of a record is made absolute. One
   that a row cannot hold, or that c_text() would make another one of, stays as it is, to be refused. */
void
make_absolute(Text* path) {
    if (!path->empty() && dsd_session::scan_path_fits(*path) && !dsd_session::has_lone_surrogate(*path)) {
        *path = dsd_session::from_c_text(absolute_path(dsd_session::c_text(*path)));
    }
}

/* make_absolute() for each file of a target, noting in @p files what was meant. */
void
make_all_absolute(SystemInput* system, std::vector<MeantFile>* files) {
    dsd_session::ProfileInput& profile = system->profile;
    for (Text* const path :
         {&system->channel_csv, &system->group_csv, &system->source_csv, &system->key_csv, &system->bandplan_csv,
          &profile.keys_hex_csv, &profile.keys_dec_csv, &profile.dmr_tg_key_csv}) {
        const Text meant = *path;
        make_absolute(path);
        if (!meant.empty()) {
            files->push_back({*path, meant});
        }
    }
}

/* Whether the decoder, which expands ~ and $NAME, opens the file @p meant when it is given @p written. */
bool
opens_what_is_meant(const Text& written, const Text& meant) {
    char opened[4096];
    int same = 0;
    return meant.empty()
           || (dsd_path_expand_user(dsd_session::c_text(written).c_str(), opened, sizeof opened) == 0
               && dsd_path_same_file(dsd_session::c_text(meant).c_str(), opened, &same) == 0 && same != 0);
}

/* Who the entry at @p place of the list is, which scans @p system. */
Text
entry_name(const SystemInput& system, std::size_t place) {
    const Text name = dsd_session::scan_entry_name(system.name, {}, system.tuner.freq_mhz);
    return !name.empty() ? name
                         : dsd_session::message_text(dsd_session::message_source(MessageId::ScanEntryPlace),
                                                     {dsd_session::number(static_cast<int>(place) + 1)});
}

ScanNote
about_entry(Message refusal, const SystemInput& system, std::size_t place) {
    return {std::move(refusal), {true, entry_name(system, place)}};
}

/* The entries of a list, with what they name among the records. */
class EntryReader {
  public:
    EntryReader(const std::vector<Row>& systems, const std::vector<Row>& profiles, ScanPlan* plan)
        : m_systems(systems), m_profiles(profiles), m_plan(plan) {}

    /* @p entries as the plan reads them, or why one of their profiles cannot be used. */
    ScanNote
    read(const std::vector<StoredScanEntry>& entries, std::vector<ScanEntryInput>* out) {
        ScanNote refused = find_systems(entries);
        for (const StoredScanEntry& entry : entries) {
            if (refused.message.id != MessageId::None) {
                break;
            }
            ScanEntryInput input;
            input.enabled = entry.enabled;
            if (entry.enabled) {
                Message refusal = read_entry(entry, &input);
                if (refusal.id != MessageId::None) {
                    refused = about_entry(std::move(refusal), input.system, out->size());
                }
                make_all_absolute(&input.system, &m_plan->files); // also those of its profile
            }
            out->push_back(std::move(input));
        }
        return refused;
    }

  private:
    struct Saved {
        SystemInput input;
        dsd_session::ScanNumber gain_db;
    };

    static bool
    names_system(const StoredScanEntry& entry) {
        return entry.enabled && entry.kind == u"system";
    }

    /* The protocol of @p entry, null for none that a list takes. */
    const ScanProtocol*
    protocol_of(const StoredScanEntry& entry) const {
        if (entry.kind == u"freq") {
            return dsd_session::scan_protocol_by_id(entry.protocol);
        }
        const auto saved = m_saved.find(entry.system_uid);
        return entry.kind == u"system" && saved != m_saved.end()
                   ? dsd_session::scan_protocol_for_flag(saved->second.input.decode_flag.text)
                   : nullptr;
    }

    /* Reads each saved system that an entry names, with its profile when an entry decrypts as it does. All entries on
       one system see it so. In the order of the systems, for the first that is refused is the one that is told. */
    ScanNote
    find_systems(const std::vector<StoredScanEntry>& entries) {
        std::set<Text> named;
        for (const StoredScanEntry& entry : entries) {
            if (names_system(entry)) {
                named.insert(entry.system_uid);
            }
        }
        std::map<Text, Text> profiles;
        for (const Row& row : m_systems) {
            if (named.erase(row.uid) != 0) {
                const StoredSystem stored = read_system(row.fields);
                m_saved[row.uid] = {system_input(stored), {{true, stored.gain_db}, stored.gain_db}};
                profiles[row.uid] = stored.profile_uid;
                m_plan->used.push_back({Store::Systems, row});
            }
        }
        std::map<Text, std::size_t> as_saved; /* with the first entry that is on it */
        for (const StoredScanEntry& entry : entries) {
            if (names_system(entry)
                && dsd_session::entry_decryption(entry.decryption_mode, protocol_of(entry))
                       == EntryDecryption::AsSaved) {
                as_saved.emplace(entry.system_uid, static_cast<std::size_t>(&entry - entries.data()));
            }
        }
        for (const Row& row : m_systems) {
            const auto first = as_saved.find(row.uid);
            if (first == as_saved.end() || profiles[row.uid].empty()) {
                continue;
            }
            SystemInput& system = m_saved[row.uid].input;
            Message refusal = use(profiles[row.uid], &system);
            if (refusal.id != MessageId::None) {
                return about_entry(std::move(refusal), system, first->second);
            }
            as_saved.erase(first);
        }
        return {};
    }

    /* Puts the profile @p uid into @p system. */
    Message
    use(const Text& uid, SystemInput* system) {
        const ProfileRefusal refusal = use_profile(m_profiles, uid, system);
        const auto row = std::find_if(m_profiles.begin(), m_profiles.end(),
                                      [&uid](const Row& profile) { return !uid.empty() && profile.uid == uid; });
        const bool noted = std::any_of(m_plan->used.begin(), m_plan->used.end(), [&uid](const UsedRecord& used) {
            return used.store == Store::Profiles && used.row.uid == uid;
        });
        if (row != m_profiles.end() && !noted) {
            m_plan->used.push_back({Store::Profiles, *row});
            m_plan->profile_references.push_back(system->profile.reference);
        }
        return profile_refused(refusal);
    }

    Message
    read_entry(const StoredScanEntry& entry, ScanEntryInput* out) {
        const ScanProtocol* const protocol = protocol_of(entry);
        const auto saved = m_saved.find(entry.system_uid);
        out->id = entry.uid;
        out->gain_db = {entry.gain_db, entry.gain_db.value};
        out->dwell_ms = {entry.dwell_ms, entry.dwell_ms.value};
        out->hold_ms = {entry.hold_ms, entry.hold_ms.value};
        out->modulation = entry.modulation;
        if (entry.kind == u"freq") {
            out->kind = ScanEntryKind::Target;
            out->system.name = entry.name;
            out->system.tuner.freq_mhz = entry.freq_mhz;
            out->system.decode_flag = {true, protocol != nullptr ? Text(protocol->decode_flag) : Text()};
            out->system_gain_db = out->gain_db;
        } else if (entry.kind == u"system" && saved != m_saved.end()) {
            out->kind = ScanEntryKind::Target;
            out->system = saved->second.input;
            out->system_gain_db = saved->second.gain_db;
        } else {
            out->kind = entry.kind == u"system" ? ScanEntryKind::MissingSystem : ScanEntryKind::None;
        }
        switch (dsd_session::entry_decryption(entry.decryption_mode, protocol)) {
            case EntryDecryption::OwnProfile: return use(entry.profile_uid, &out->system);
            case EntryDecryption::NoKeys: take_no_keys(&out->system); break;
            case EntryDecryption::Unknown: return {MessageId::ScanEntryDecryption, {}};
            case EntryDecryption::AsSaved:
            case EntryDecryption::Nothing: break;
        }
        return {};
    }

    static void
    take_no_keys(SystemInput* system) {
        system->key_type.clear();
        system->key_value.clear();
        system->key_csv.clear();
        system->force_key = {true, 0};
        dsd_session::ProfileInput& profile = system->profile;
        profile.keys_hex_csv.clear();
        profile.keys_dec_csv.clear();
        profile.dmr_tg_key_csv.clear();
        profile.dmr_tg_key_clear = true;
        profile.clear_keys = true;
        profile.force = {true, 0};
    }

    const std::vector<Row>& m_systems;
    const std::vector<Row>& m_profiles;
    ScanPlan* m_plan;
    std::map<Text, Saved> m_saved;
};

dsd_session::ScanTargetsInput
targets_input(const StoredScanList& list, const ScanPlan& plan) {
    dsd_session::ScanTargetsInput out;
    out.source = plan.list.tuner.source_is_text ? plan.list.tuner.source : Text();
    /* By their texts: a fraction or a yes is a number as well, but none that a list takes. */
    out.dwell_ms.valid = dsd_session::parse_int(list.dwell_ms.text, &out.dwell_ms.value);
    out.hold_ms.valid = dsd_session::parse_int(list.hold_ms.text, &out.hold_ms.value);
    out.group_csv = plan.list.group_csv;
    out.source_csv = plan.list.source_csv;
    return out;
}

void
warn(const Message& message, ScanPlan* plan) {
    if (message.id != MessageId::None) {
        plan->warnings.push_back({message, {}});
    }
}

/* ScanSideFile when a file that the targets @p built name cannot be read, about the entry of @p entries that names
   it. */
ScanNote
side_files_refusal(const dsd_session::BuiltScanTargets& built, const std::vector<ScanEntryInput>& entries) {
    for (std::size_t i = 0; i < built.paths.size(); ++i) {
        Message refusal = scan_side_files_error({built.paths[i]});
        if (refusal.id != MessageId::None) {
            const int entry = built.path_entries[i];
            return entry < 0 ? ScanNote{std::move(refusal), {}}
                             : about_entry(std::move(refusal), entries[static_cast<std::size_t>(entry)].system,
                                           static_cast<std::size_t>(entry));
        }
    }
    return {};
}

/* ScanSideFile when the decoder would open other files than @p list means for the list itself. */
Message
list_files_refusal(const StoredScanList& list, const ScanPlan& plan) {
    const bool meant = opens_what_is_meant(plan.list.group_csv, list.group_csv)
                       && opens_what_is_meant(plan.list.source_csv, list.source_csv);
    return {meant ? MessageId::None : MessageId::ScanSideFile, {}};
}

/* The targets of its own entries. */
ScanNote
plan_entries(const StoredScanList& list, const Text& uid, const std::vector<Row>& systems,
             const std::vector<Row>& profiles, const dsd_session::StartPrefs& prefs, ScanPlan* plan) {
    dsd_session::ScanTargetsInput input = targets_input(list, *plan);
    ScanNote refused = EntryReader(systems, profiles, plan).read(list.entries, &input.entries);
    if (refused.message.id != MessageId::None) {
        return refused;
    }
    dsd_session::BuiltScanTargets built = dsd_session::build_scan_targets(input);
    plan->warnings = std::move(built.warnings);
    if (built.refusal.message.id != MessageId::None) {
        if (built.refused_entry < 0 || built.refusal.name.present) {
            return built.refusal;
        }
        const auto place = static_cast<std::size_t>(built.refused_entry);
        return about_entry(built.refusal.message, input.entries[place].system, place);
    }
    warn(dsd_session::analog_rate_warning(plan->list.tuner, built.tetra, prefs, built.analog), plan);
    refused.message = dsd_session::airspy_target_error(plan->list.tuner.source, built.target_hz);
    if (refused.message.id == MessageId::None && !dsd_session::scan_list_id_valid(uid)) {
        refused.message.id = MessageId::ScanListId;
    }
    if (refused.message.id == MessageId::None) {
        refused = side_files_refusal(built, input.entries);
    }
    if (refused.message.id == MessageId::None) {
        refused.message = list_files_refusal(list, *plan);
    }
    if (refused.message.id == MessageId::None) {
        plan->csv.swap(built.csv);
        plan->first_freq_mhz = built.first_freq_mhz;
        plan->tetra = built.tetra;
        for (std::size_t i = 0; i < input.entries.size(); ++i) {
            if (input.entries[i].enabled) {
                plan->targets.push_back(entry_name(input.entries[i].system, i));
            }
        }
    }
    return refused;
}

/* Why the file @p path is no import with targets that can be read; None when it is one. */
Message
import_refusal(const Text& path) {
    if (path.empty()) {
        return {MessageId::ScanFileNone, {}};
    }
    const bool whole = !dsd_session::has_lone_surrogate(path) && path.find(u'\0') == Text::npos;
    char opened[DSD_APP_IMPORT_PATH_MAX];
    dsd_app_import_entry entry = {};
    dsd_app_import_state state = DSD_APP_IMPORT_NO_RECORD;
    if (whole && dsd_path_expand_user(dsd_session::c_text(path).c_str(), opened, sizeof opened) == 0) {
        state = dsd_app_import_read(opened, &entry);
    }
    if (state == DSD_APP_IMPORT_UNREADABLE) {
        return {MessageId::ScanFileUnreadable, {dsd_session::from_c_text(dsd_app_import_shown_name(&entry))}};
    }
    const bool targets =
        state == DSD_APP_IMPORT_VALID && std::strcmp(entry.record.rr.kind, "targets") == 0 && is_readable_file(path);
    return {targets ? MessageId::None : MessageId::ScanFileGone, {}};
}

/* The targets of an imported file. */
Message
plan_file(const StoredScanList& list, const Text& uid, const dsd_session::StartPrefs& prefs, ScanPlan* plan) {
    if (!dsd_session::scan_list_id_valid(uid)) {
        return {MessageId::ScanListId, {}};
    }
    Message refusal;
    refusal.id = dsd_session::scan_list_error(targets_input(list, *plan));
    if (refusal.id == MessageId::None) {
        refusal = import_refusal(list.targets_csv);
    }
    for (const Text& path : {plan->list.group_csv, plan->list.source_csv}) {
        if (refusal.id == MessageId::None && dsd_session::has_lone_surrogate(path)) {
            refusal = scan_side_files_error({path}); // c_text() would make another path of it
        }
    }
    if (refusal.id == MessageId::None) {
        refusal = scan_fallback_error(plan->list.group_csv, plan->list.source_csv);
    }
    if (refusal.id != MessageId::None) {
        return refusal;
    }
    char detail[512] = {};
    std::uint32_t first_hz = 0;
    if (dsd_app_trunk_scan_validate_bundle(dsd_session::c_text(list.targets_csv).c_str(), nullptr, &first_hz, detail,
                                           sizeof detail)
        != 0) {
        return {MessageId::ReaderSaid, {dsd_session::from_c_text(detail)}};
    }
    ScanFileTargets targets;
    refusal = read_scan_file(list.targets_csv, &targets);
    if (refusal.id == MessageId::None) {
        refusal = dsd_session::airspy_target_error(plan->list.tuner.source, targets.hz);
    }
    if (refusal.id == MessageId::None) {
        refusal = list_files_refusal(list, *plan);
    }
    if (refusal.id != MessageId::None) {
        return refusal;
    }
    warn(dsd_session::analog_rate_warning(plan->list.tuner, targets.tetra, prefs, targets.analog), plan);
    char mhz[32];
    DSD_SNPRINTF(mhz, sizeof mhz, "%u.%06u", static_cast<unsigned>(first_hz / 1000000U),
                 static_cast<unsigned>(first_hz % 1000000U));
    plan->first_freq_mhz = dsd_session::from_c_text(mhz);
    plan->targets_csv = list.targets_csv;
    plan->tetra = targets.tetra;
    return {};
}

} // namespace

ScanPlan::~ScanPlan() {
    if (!csv.empty()) {
        DSD_SECURE_ZERO(&csv[0], csv.size());
    }
}

ScanPlan
plan_scan(const StoredScanList& list, const Text& uid, const std::vector<Row>& systems,
          const std::vector<Row>& profiles, const dsd_session::StartPrefs& prefs) {
    ScanPlan plan;
    if (list.is_draft) {
        plan.refusal.message.id = MessageId::ScanDraft;
        return plan;
    }
    plan.list = scan_list_input(list);
    (void)dsd_session::apply_app_receiver(&plan.list, prefs.app_receiver);
    make_absolute(&plan.list.group_csv);
    make_absolute(&plan.list.source_csv);
    plan.file_stem = dsd_session::scan_list_file_stem(list.name, 1);
    const dsd_session::SessionArgsError error = dsd_session::scan_receiver_error(plan.list.tuner, prefs);
    if (error != dsd_session::SessionArgsError::None) {
        plan.refusal.message = dsd_session::error_message(error);
    } else if (list.target_source == u"csv") {
        plan.refusal = {plan_file(list, uid, prefs, &plan), {}};
    } else if (list.target_source != u"entries") {
        plan.refusal.message.id = MessageId::ScanTargetSource;
    } else {
        plan.refusal = plan_entries(list, uid, systems, profiles, prefs, &plan);
    }
    return plan;
}

} // namespace dsd_library
