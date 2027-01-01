// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "library_references.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_fields.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/session_scan_protocols.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/key_profile_ref.h>
#include <dsd-neo/runtime/path_policy.h>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_merge.h"
#include "record_table.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

using dsd_session::MessageId;

const std::vector<Row>&
rows_of(const Loaded& now, Store store) {
    return now.at(store).stored.rows;
}

bool
whole(const Loaded& now, Store store) {
    return now.at(store).stored.state == StoredRows::State::Whole;
}

/* ---- A profile ---- */

/* What a start asks of a decryption profile. */
struct ProfileFacts {
    Text protocol;
    bool legacy = false;
    bool vendor = false;
    /* It was made ready for the decoder, and both of its references are ones. */
    bool usable = false;
};

bool
is_reference(const Value& value) {
    const std::string text = dsd_session::c_text(text_of(value));
    return text.size() == std::strlen(text.c_str()) && dsd_key_profile_ref_valid(text.c_str()) != 0;
}

/* A start reads the compiled form; one that has none yet gets it from these fields. */
ProfileFacts
facts_of(const Fields& profile) {
    ProfileFacts out;
    const auto compiled = profile.find(u"compiled");
    if (compiled != profile.end() && value_of(compiled->second).kind == Kind::Object) {
        const Fields form = members_of(compiled->second);
        out.protocol = text_of(value_in(form, u"decryptionProtocol"));
        out.legacy = flag_of(value_in(form, u"decryptionLegacy"));
        out.vendor = text_of(value_in(form, u"decryptionSelectionMode")) == u"vendor";
        out.usable =
            is_reference(value_in(profile, u"runtimeRef")) && is_reference(value_in(form, u"decryptionProfileRef"));
        return out;
    }
    out.protocol = text_of(value_in(profile, u"protocol"));
    out.legacy = flag_of(value_in(profile, u"legacy"));
    out.vendor = text_of(value_in(profile, u"mode")) == u"vendor";
    return out;
}

/* Whether @p profile is for what @p decode_flag decodes. */
bool
fits(const ProfileFacts& profile, const Text& decode_flag) {
    dsd_session::SystemInput system;
    system.decode_flag.text = decode_flag;
    system.profile.protocol = profile.protocol;
    system.profile.legacy = profile.legacy;
    return dsd_session::profile_compatible(system);
}

/* ---- A scan entry ---- */

/* What an entry decodes: of a saved system what that does. */
class EntryModes {
  public:
    explicit EntryModes(const Loaded& now) : m_now(now) {}

    Text
    decode_flag(const StoredScanEntry& entry) const {
        if (entry.kind == u"freq") {
            const dsd_session::ScanProtocol* const protocol = dsd_session::scan_protocol_by_id(entry.protocol);
            return protocol != nullptr ? protocol->decode_flag : Text();
        }
        if (entry.kind != u"system") {
            return Text();
        }
        const Row* const system = find_row(rows_of(m_now, Store::Systems), Store::Systems, entry.system_uid);
        return system != nullptr ? read_system(system->fields).decode_flag : Text();
    }

    /* Whether what the entry says of keys counts. */
    bool
    takes_keys(const StoredScanEntry& entry) const {
        const dsd_session::ScanProtocol* protocol = nullptr;
        if (entry.kind == u"freq") {
            protocol = dsd_session::scan_protocol_by_id(entry.protocol);
        } else if (entry.kind == u"system") {
            protocol = dsd_session::scan_protocol_for_flag(decode_flag(entry));
        }
        return dsd_session::scan_protocol_takes_keys(protocol);
    }

  private:
    const Loaded& m_now;
};

/* Whether the entry runs, and with the profile it names. */
bool
chooses_profile(const StoredScanEntry& entry, const EntryModes& modes) {
    return entry.enabled && entry.decryption_mode == u"profile" && !entry.profile_uid.empty()
           && modes.takes_keys(entry);
}

/* Why @p entry cannot run with @p profile; None when it can. */
MessageId
entry_error(const StoredScanEntry& entry, const ProfileFacts& profile, const EntryModes& modes) {
    if (!fits(profile, modes.decode_flag(entry))) {
        return MessageId::TargetProfileProtocol;
    }
    return profile.vendor ? MessageId::TargetVendorProfile : MessageId::None;
}

/* ---- The verdicts ---- */

Verdict
refused(MessageId message) {
    Verdict out;
    out.status = Status::ProfileMismatch;
    out.message.id = message;
    return out;
}

Verdict
refused(Status status) {
    Verdict out;
    out.status = status;
    return out;
}

/* The profile @p uid in @p out, or why it cannot be named: there is none or, for one that is named @p newly, it cannot be
   used. */
Status
profile_in(const Loaded& now, const Text& uid, bool newly, ProfileFacts* out) {
    const Row* const profile = find_row(rows_of(now, Store::Profiles), Store::Profiles, uid);
    if (profile == nullptr) {
        return whole(now, Store::Profiles) ? Status::ProfileMissing : Status::CannotRead;
    }
    *out = facts_of(profile->fields);
    return newly && !out->usable ? Status::ProfileUnusable : Status::Ok;
}

/* The entries of all scan lists. */
std::vector<StoredScanEntry>
all_entries(const Loaded& now) {
    std::vector<StoredScanEntry> out;
    for (const Row& list : rows_of(now, Store::ScanLists)) {
        const std::vector<StoredScanEntry> entries = read_scan_list(list.fields).entries;
        out.insert(out.end(), entries.begin(), entries.end());
    }
    return out;
}

Verdict
judge_system(const Loaded& now, const Fields& before, const Fields& next) {
    const StoredSystem was = read_system(before);
    const StoredSystem system = read_system(next);
    const bool newly = system.profile_uid != was.profile_uid;
    if (system.profile_uid.empty() || (!newly && system.decode_flag == was.decode_flag)) {
        return Verdict();
    }
    ProfileFacts profile;
    const Status status = profile_in(now, system.profile_uid, newly, &profile);
    if (status != Status::Ok) {
        return refused(status);
    }
    return fits(profile, system.decode_flag) ? Verdict() : refused(MessageId::ProfileProtocol);
}

/* Whether @p entry names a system that is not among those that could be read. */
bool
has_lost_system(const Loaded& now, const StoredScanEntry& entry) {
    return entry.kind == u"system" && !whole(now, Store::Systems)
           && find_row(rows_of(now, Store::Systems), Store::Systems, entry.system_uid) == nullptr;
}

Verdict
judge_scan_list(const Loaded& now, const Fields& before, const Fields& next) {
    const EntryModes modes(now);
    const std::vector<StoredScanEntry> old = read_scan_list(before).entries;
    const std::vector<StoredScanEntry> entries = read_scan_list(next).entries;
    for (const StoredScanEntry& entry : entries) {
        const bool stays =
            std::any_of(old.begin(), old.end(), [&entry](const StoredScanEntry& e) { return same(e, entry); });
        if (stays || !chooses_profile(entry, modes)) {
            continue;
        }
        ProfileFacts profile;
        const auto was = std::find_if(old.begin(), old.end(), [&](const StoredScanEntry& e) {
            return e.uid == entry.uid && e.profile_uid == entry.profile_uid && chooses_profile(e, modes);
        });
        const Status status = has_lost_system(now, entry)
                                  ? Status::CannotRead
                                  : profile_in(now, entry.profile_uid, was == old.end(), &profile);
        if (status != Status::Ok) {
            return refused(status);
        }
        const MessageId error = entry_error(entry, profile, modes);
        if (error != MessageId::None) {
            return refused(error);
        }
    }
    return Verdict();
}

/* The first reason why a system or a scan entry that names the profile @p uid could not run with @p profile; None when
   all could. @p named says whether there is one. */
MessageId
misfit_of(const Loaded& now, const Text& uid, const ProfileFacts& profile, bool* named) {
    MessageId first = MessageId::None;
    const auto note = [&first, named](MessageId error) {
        *named = true;
        first = first == MessageId::None ? error : first;
    };
    for (const Row& row : rows_of(now, Store::Systems)) {
        const StoredSystem system = read_system(row.fields);
        if (system.profile_uid == uid) {
            note(fits(profile, system.decode_flag) ? MessageId::None : MessageId::ProfileProtocol);
        }
    }
    const EntryModes modes(now);
    for (const StoredScanEntry& entry : all_entries(now)) {
        if (entry.profile_uid == uid && chooses_profile(entry, modes)) {
            note(entry_error(entry, profile, modes));
        }
    }
    return first;
}

Verdict
judge_profile(const Loaded& now, const Text& uid, const Fields& before, const Fields& next) {
    const ProfileFacts was = facts_of(before);
    const ProfileFacts is = facts_of(next);
    const bool other = was.protocol != is.protocol || was.legacy != is.legacy || was.vendor != is.vendor;
    const bool lost = was.usable && !is.usable;
    if (!other && !lost) {
        return Verdict();
    }
    /* A new one mostly has an id of its own, that nothing names: what cannot be read does not stand in its way. */
    if (!before.empty() && (!whole(now, Store::Systems) || !whole(now, Store::ScanLists))) {
        return refused(Status::CannotRead);
    }
    bool named = false;
    const MessageId misfit = misfit_of(now, uid, is, &named);
    if (other && misfit != MessageId::None) {
        return refused(misfit);
    }
    return named && lost ? refused(Status::ProfileUnusable) : Verdict();
}

/* ---- Files ---- */

/* The fields of @p fields among @p keys that hold a path, as @p as if that is not null. */
void
add_files(const Fields& fields, const std::vector<const char16_t*>& keys, const char16_t* as,
          std::vector<NamedFile>* out) {
    for (const char16_t* const key : keys) {
        const Text path = text_of(value_in(fields, key));
        if (!path.empty()) {
            out->push_back({as != nullptr ? as : key, path});
        }
    }
}

/* Calls @p visit with each of a vendor's @p arguments that names its key file, with what stands before the path in it, and
   with the path. */
template <typename Visit>
void
visit_vendor_files(std::vector<Json>* arguments, const Visit& visit) {
    const Text option = u"--dmr-vertex-ks-csv";
    bool is_next = false;
    for (Json& argument : *arguments) {
        const Text text = text_of(value_of(argument));
        if (is_next) {
            visit(&argument, Text(), text);
        } else if (text.compare(0, option.size() + 1, option + u"=") == 0) {
            visit(&argument, option + u"=", text.substr(option.size() + 1));
        }
        is_next = !is_next && text == option;
    }
}

/* The fields of a profile's compiled form that name a file. */
constexpr const char16_t* kCompiledFiles[] = {u"keyCsvPath", u"keysHexCsvPath", u"keysDecCsvPath", u"dmrTgKeyCsvPath"};
constexpr const char16_t* kVendorArguments = u"decryptionVendorArgs";

/* @p path as a function that opens a file for the user makes it, links resolved; empty with errno when it is not there. */
std::string
opened_path(const Text& path) {
    char expanded[4096];
    char resolved[4096];
    if (dsd_path_expand_user(dsd_session::c_text(path).c_str(), expanded, sizeof expanded) != 0
        || dsd_path_canonical(expanded, resolved, sizeof resolved) != 0) {
        return std::string();
    }
    return resolved;
}

/* Whether one of @p picked was picked for the very field of @p file. */
bool
has_pick(const NamedFile& file, const std::vector<PickedFile>& picked) {
    return std::any_of(picked.begin(), picked.end(),
                       [&file](const PickedFile& pick) { return pick.path == file.path && pick.key == file.key; });
}

/* Whether @p now is the file @p path with the record that was picked for the field @p key, by all who picked it. */
bool
is_picked(const Text& path, const PickedFile& now, const std::vector<PickedFile>& picked, const Text& key) {
    bool found = false;
    for (const PickedFile& pick : picked) {
        if (pick.path != path || pick.key != key) {
            continue;
        }
        const bool no_record = pick.record.object.kind == 0 && now.record.object.kind == 0;
        if (dsd_file_mark_same(&pick.mark, &now.mark) != 1
            || (!no_record && dsd_file_mark_same(&pick.record, &now.record) != 1)) {
            return false;
        }
        found = true;
    }
    return found;
}

/* Whether @p file leads out of the managed folders, or to the file with the record that was picked there for it. */
bool
is_as_picked(const NamedFile& file, Picks* picks) {
    auto known = picks->looked.find(file.path);
    if (known == picks->looked.end()) {
        Picks::Look look;
        look.elsewhere = dsd_managed_place_of(dsd_session::c_text(file.path).c_str(), 1) == DSD_MANAGED_ELSEWHERE;
        if (!look.elsewhere) {
            look.now = pick_file(file.path);
        }
        known = picks->looked.emplace(file.path, std::move(look)).first;
    }
    return known->second.elsewhere || is_picked(file.path, known->second.now, picks->picked, file.key)
           || (!has_pick(file, picks->picked) && is_picked(file.path, known->second.now, picks->picked, Text()));
}

} // namespace

PickedFile
pick_file(const Text& path, const Text& key) {
    PickedFile out;
    out.path = path;
    out.key = key;
    const std::string opened = opened_path(path);
    const FileLook record = opened.empty() ? FileLook() : look_at(opened + ".rr");
    if (record.there != FileLook::There::Unknown) { /* else it could be another import by now */
        out.mark = look_at(opened).mark;
        out.record = record.mark;
    }
    return out;
}

Verdict
judge(const Loaded& now, Store store, const Text& uid, const Fields& before, const Fields& next) {
    switch (store) {
        case Store::Systems: return judge_system(now, before, next);
        case Store::ScanLists: return judge_scan_list(now, before, next);
        case Store::Profiles: return judge_profile(now, uid, before, next);
        case Store::Settings:
        default: return Verdict();
    }
}

Status
judge_removal(const Loaded& now, const Text& uid) {
    const std::vector<Row>& systems = rows_of(now, Store::Systems);
    const std::vector<StoredScanEntry> entries = all_entries(now);
    const EntryModes modes(now);
    const bool used =
        std::any_of(systems.begin(), systems.end(),
                    [&uid](const Row& row) { return text_of(value_in(row.fields, u"decryptionProfileUid")) == uid; })
        || std::any_of(entries.begin(), entries.end(), [&uid, &modes](const StoredScanEntry& entry) {
               return entry.profile_uid == uid && modes.takes_keys(entry);
           });
    if (used) {
        return Status::InUse;
    }
    return whole(now, Store::Systems) && whole(now, Store::ScanLists) ? Status::Ok : Status::CannotRead;
}

std::vector<ListUser>
lists_with(const Loaded& now, const Text& uid) {
    std::vector<ListUser> out;
    for (const Row& row : rows_of(now, Store::ScanLists)) {
        const StoredScanList list = read_scan_list(row.fields);
        if (std::any_of(list.entries.begin(), list.entries.end(), [&uid](const StoredScanEntry& entry) {
                return entry.enabled && entry.kind == u"system" && entry.system_uid == uid;
            })) {
            out.push_back({row.uid, list.name});
        }
    }
    return out;
}

std::vector<NamedFile>
files_of(Store store, const Fields& fields) {
    std::vector<NamedFile> out;
    if (store == Store::Systems) {
        add_files(fields, {u"chanCsvPath", u"groupCsvPath", u"keyCsvPath", u"p25BandplanCsvPath", u"srcCsvPath"},
                  nullptr, &out);
    } else if (store == Store::ScanLists) {
        if (text_of(value_in(fields, u"targetSource")) == u"csv") {
            add_files(fields, {u"targetsCsvPath"}, nullptr, &out);
        }
        add_files(fields, {u"groupCsvPath", u"srcCsvPath"}, nullptr, &out);
    } else if (store == Store::Profiles) {
        add_files(fields, {u"legacyCsvPath", u"mappingCsvPath", u"vendorCsvPath"}, nullptr, &out);
        const auto compiled = fields.find(u"compiled");
        if (compiled != fields.end()) {
            const Fields form = members_of(compiled->second);
            add_files(form, std::vector<const char16_t*>(std::begin(kCompiledFiles), std::end(kCompiledFiles)),
                      u"compiled", &out);
            const auto arguments = form.find(kVendorArguments);
            std::vector<Json> all = arguments != form.end() ? elements_of(arguments->second) : std::vector<Json>();
            visit_vendor_files(&all, [&out](Json* /*argument*/, const Text& /*before*/, const Text& path) {
                out.push_back({u"compiled", path});
            });
        }
    }
    return out;
}

void
rename_files(Store store, const std::function<Text(const NamedFile& file)>& renamed, Fields* fields) {
    const std::vector<NamedFile> files = files_of(store, *fields);
    const auto compiled = fields->find(u"compiled");
    bool in_compiled = false;
    for (const NamedFile& file : files) {
        const Text path = renamed(file);
        if (path != file.path && file.key == u"compiled") {
            in_compiled = true;
        } else if (path != file.path) {
            (*fields)[file.key] = text_json(path);
        }
    }
    if (!in_compiled) {
        return;
    }
    Fields form = members_of(compiled->second);
    for (const char16_t* const key : kCompiledFiles) {
        const Text path = text_of(value_in(form, key));
        if (!path.empty()) {
            form[key] = text_json(renamed({u"compiled", path}));
        }
    }
    const auto arguments = form.find(kVendorArguments);
    if (arguments != form.end() && value_of(arguments->second).kind == Kind::List) {
        std::vector<Json> all = elements_of(arguments->second);
        visit_vendor_files(&all, [&renamed](Json* argument, const Text& before, const Text& path) {
            *argument = text_json(before + renamed({u"compiled", path}));
        });
        arguments->second = list_json(all);
    }
    compiled->second = object_json(form);
}

void
end_site(Fields* system) {
    const std::pair<const char16_t*, Json> ended[] = {
        {u"rrSid", whole_json(0)},         {u"rrSiteId", whole_json(0)},      {u"avoidSite", flag_json(false)},
        {u"siteName", text_json(Text())},  {u"siteLat", whole_json(0)},       {u"siteLon", whole_json(0)},
        {u"hasSitePos", flag_json(false)}, {u"place", object_json(Fields())}, {u"rrSiteFreqsHz", list_json({})}};
    for (const auto& field : ended) {
        if (system->count(field.first) != 0) {
            (*system)[field.first] = field.second;
        }
    }
}

void
clear_files(Store store, const std::vector<Text>& keys, bool ends_site, Fields* fields) {
    if (keys.empty()) {
        return;
    }
    Fields next = *fields;
    for (const Text& key : keys) {
        next[key] = text_json(Text());
        if (key == u"targetsCsvPath") {
            next[u"isDraft"] = flag_json(true);
        }
    }
    if (ends_site) {
        end_site(&next);
    }
    settle(store, *fields, next, &next);
    *fields = std::move(next);
}

std::function<bool(Saved*)>
files_as_picked(Store store, const Fields& before, const Fields& next, const std::shared_ptr<Picks>& picks) {
    const std::vector<NamedFile> old = files_of(store, before);
    std::vector<NamedFile> named = files_of(store, next);
    const auto is_old = [&old, &picks](const NamedFile& file) {
        return std::any_of(old.begin(), old.end(), [&file](const NamedFile& o) { return o.path == file.path; })
               && !has_pick(file, picks->picked);
    };
    named.erase(std::remove_if(named.begin(), named.end(), is_old), named.end());
    if (named.empty()) {
        return nullptr;
    }
    return [store, named, picks](Saved* saved) {
        std::vector<Text> changed;
        for (const NamedFile& file : named) {
            if (!is_as_picked(file, picks.get())
                && std::find(changed.begin(), changed.end(), file.key) == changed.end()) {
                changed.push_back(file.key);
            }
        }
        if (!changed.empty()) {
            saved->status = Status::FileChanged;
            saved->clashes = clashes_of(store, changed, Fields());
        }
        return changed.empty();
    };
}

NamedPlace
place_named(const std::string& path, bool expanded) {
    NamedPlace out;
    char opened[4096];
    char resolved[4096];
    out.path = path;
    if (expanded) {
        if (dsd_path_expand_user(path.c_str(), opened, sizeof opened) != 0) {
            return out;
        }
        out.path = opened;
    }
    if (dsd_path_object(out.path.c_str(), &out.object) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            char name[4096] = "";
            out.there = NamedPlace::There::No;
            out.name_told = dsd_managed_import_name(out.path.c_str(), name, sizeof name) != DSD_MANAGED_UNTOLD;
            out.name = name;
        }
    } else if (dsd_path_canonical(out.path.c_str(), resolved, sizeof resolved) == 0) {
        out.there = NamedPlace::There::Yes;
        out.path = resolved;
    }
    return out;
}

} // namespace dsd_library
