// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Imports that go, with their records and bundles: those the user picked, and the records that are left of others.
 *
 * Who names them is worked out on the rows before the lock is asked for, as every change is (library_commit.h), and so
 * is whose a bundle is and what is in it; the shared lock is held for that. With the lock each import is looked at
 * again, and each list that was read; then the stores are put in place, and then the files go in one change of
 * <dsd-neo/app_control/import_change.h>.
 *
 * That another record has a bundle is seen before the lock alone. No program makes a second record for one
 * (dsd_app_import_put_record()): a copy made by hand has it, and a hand asks for no lock.
 */

#include <dsd-neo/app_control/library.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_change.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_merge.h"
#include "library_namings.h"
#include "library_references.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr char kBundles[] = "imports/bundles/";
/* So many records that are left go with one hold of the lock. A change takes 4,096, but compares each with each:
   seconds, in which no other program saves anything. */
constexpr std::size_t kMostLeft = 256;

/* ---- What goes ---- */

/* An import that is to go. */
struct Goner {
    dsd_app_import_entry entry = {};
    /* Below the config folder. */
    std::string name;
    /* The id of its bundle; empty for none. */
    std::string bundle;
    /* That goes with it, and these are the files in it. */
    bool with_bundle = false;
    std::vector<dsd_file_object_t> inside;
};

/* All imports, freed at the end. */
class ImportList {
  public:
    ImportList() = default;

    ~ImportList() { dsd_app_import_list_free(&m_list); }

    ImportList(const ImportList&) = delete;
    ImportList& operator=(const ImportList&) = delete;

    Status
    read() {
        dsd_app_import_list_free(&m_list);
        const dsd_app_imports_answer answer = dsd_app_import_list_read(&m_list);
        return answer == DSD_APP_IMPORTS_READ   ? Status::Ok
               : answer == DSD_APP_IMPORTS_BUSY ? Status::Busy
                                                : Status::CannotRead;
    }

    const dsd_app_import_entry*
    begin() const {
        return m_list.entries;
    }

    /* The first of those whose file is gone. */
    const dsd_app_import_entry*
    gone() const {
        return m_list.entries + m_list.count;
    }

    const dsd_app_import_entry*
    end() const {
        return gone() + m_list.gone;
    }

  private:
    dsd_app_import_list m_list = {};
};

struct Removal {
    std::vector<dsd_app_import_entry> picked;
    std::vector<FileUser> may_lose;
    /* Of all that were picked: the answer when there is no memory left for a better one. */
    std::vector<std::string> paths;
    bool only_asked = false;
    std::uint64_t deadline_ns = 0;

    /* What follows is made anew for each try. */
    std::vector<Goner> goners;
    Namings namings;
    std::shared_ptr<dsd_app_import_change> change;
    /* It is known who names them: Removed::users. */
    bool asked = false;
    /* All was as it was to be, and the stores were about to be put in place. */
    bool begun = false;
    Removed out;
};

bool
same_mark(const dsd_file_mark_t& a, const dsd_file_mark_t& b) {
    return a.object.kind == 0 ? b.object.kind == 0 : dsd_file_mark_same(&a, &b) == 1;
}

/* Whether @p a and @p b saw the same import, or both nothing. */
bool
same_seen(const dsd_app_import_seen& a, const dsd_app_import_seen& b) {
    const bool bundle = a.bundle.kind == 0 ? b.bundle.kind == 0 : dsd_file_object_same(&a.bundle, &b.bundle) == 1;
    return bundle && same_mark(a.file, b.file) && same_mark(a.record, b.record);
}

std::string
import_name(const char* path) {
    char name[2 * DSD_APP_IMPORT_PATH_MAX] = "";
    (void)dsd_managed_import_name(path, name, sizeof name);
    return name;
}

Goner
goner_of(const dsd_app_import_entry& entry) {
    const std::string bundles = kBundles;
    Goner out;
    out.entry = entry;
    out.name = import_name(entry.path);
    const bool inside = out.name.compare(0, bundles.size(), bundles) == 0;
    const std::size_t end = inside ? out.name.find('/', bundles.size()) : std::string::npos;
    out.bundle = end != std::string::npos ? out.name.substr(bundles.size(), end - bundles.size())
                                          : std::string(entry.record.bundle);
    return out;
}

/* The bundle that @p goner has is there. */
bool
has_bundle(const Goner& goner) {
    return goner.entry.seen.bundle.kind != 0;
}

/* Whether @p entry is the import @p goner. By its path: two records can be one file with two names. */
bool
is_goner(const dsd_app_import_entry& entry, const Goner& goner) {
    return std::strcmp(entry.path, goner.entry.path) == 0
           || (dsd_file_object_same(&entry.seen.record.object, &goner.entry.seen.record.object) == 1
               && dsd_strcasecmp(import_name(entry.path).c_str(), goner.name.c_str()) == 0);
}

/* Whether the record of @p entry has the bundle of @p goner too, or may: one that nobody understands and that lies in
   no bundle may have any. */
bool
may_have_bundle(const dsd_app_import_entry& entry, const Goner& goner) {
    if (entry.seen.bundle.kind != 0) {
        return dsd_file_object_same(&entry.seen.bundle, &goner.entry.seen.bundle) != 0;
    }
    return dsd_strcasecmp(goner.bundle.c_str(), entry.record.bundle) == 0
           || (entry.state == DSD_APP_IMPORT_UNREADABLE && entry.record.rr.kind[0] == '\0');
}

/* Whether @p goner has a bundle that is there, and no other record of @p all has it, not even one that goes as well. */
bool
takes_bundle(const ImportList& all, const Goner& goner) {
    const bool has_one = goner.entry.state != DSD_APP_IMPORT_NO_RECORD && has_bundle(goner);
    return has_one && std::none_of(all.begin(), all.end(), [&goner](const dsd_app_import_entry& entry) {
               return may_have_bundle(entry, goner) && !is_goner(entry, goner);
           });
}

struct Names {
    std::vector<std::string> all;
    bool failed = false;
};

/* Nothing can be thrown through the walk. */
int
add_name(const char* name, void* user) {
    Names* const names = static_cast<Names*>(user);
    try {
        names->all.emplace_back(name);
    } catch (const std::exception&) {
        names->failed = true;
    }
    return names->failed ? 1 : 0;
}

/* Adds the files in the folder @p path, and in those in it, to @p out; of a link what it leads to. False when that
   cannot be told. */
bool
read_objects(const std::string& path, std::vector<dsd_file_object_t>* out) {
    std::vector<std::string> folders(1, path);
    while (!folders.empty()) {
        const std::string folder = folders.back();
        Names names;
        folders.pop_back();
        if (dsd_dir_list_all(folder.c_str(), add_name, &names) != 0 || names.failed) {
            return false;
        }
        for (const std::string& name : names.all) {
            std::string at = folder;
            at.append("/").append(name);
            dsd_path_type type = DSD_PATH_TYPE_OTHER;
            dsd_file_object_t object;
            const int there = dsd_path_type_nofollow(at.c_str(), &type);
            if (there == 1 && type == DSD_PATH_TYPE_DIR) {
                folders.push_back(at);
            } else if (there == 1 && dsd_path_object(at.c_str(), &object) == 0) {
                out->push_back(object);
            } else if (there < 0 || errno != ENOENT) { /* a link to nowhere is told by its name */
                return false;
            }
        }
    }
    return true;
}

/* Whether @p object is one of @p files: 1, 0, or -1 when they do not compare. */
int
is_among(const std::vector<dsd_file_object_t>& files, const dsd_file_object_t& object) {
    int found = 0;
    for (auto file = files.begin(); found == 0 && file != files.end(); ++file) {
        found = dsd_file_object_same(&*file, &object);
    }
    return found;
}

/* Whether the import @p goner, or a file of the bundle that goes with it, is at @p place: 1, 0, or -1 when nobody can
   tell. By the file; only one that is not there by its name, whatever the case of its letters. */
int
is_at(const Goner& goner, const NamedPlace& place) {
    const dsd_file_object_t& file = goner.entry.seen.file.object;
    if (place.there == NamedPlace::There::Unknown) {
        return -1;
    }
    if (place.there == NamedPlace::There::Yes) {
        const int same = file.kind != 0 ? dsd_file_object_same(&file, &place.object) : 0;
        return same != 0 ? same : is_among(goner.inside, place.object);
    }
    if (file.kind != 0 && !goner.with_bundle) {
        return 0;
    }
    const std::string bundle = kBundles + goner.bundle + "/";
    const bool same = file.kind == 0 && dsd_strcasecmp(place.name.c_str(), goner.name.c_str()) == 0;
    const bool inside = goner.with_bundle && dsd_strncasecmp(place.name.c_str(), bundle.c_str(), bundle.size()) == 0;
    return place.name_told ? static_cast<int>(same || inside) : -1;
}

/* Who of @p goners is at a place, asked once for each. */
class Finder {
  public:
    explicit Finder(const std::vector<Goner>& goners) : m_goners(goners) {}

    /* False when nobody can tell; else @p out is null for none. */
    bool
    find(const NamedPlace& place, const Goner** out) {
        const auto known = m_found.find(&place);
        if (known != m_found.end()) {
            *out = known->second.second;
            return known->second.first;
        }
        int at = 0;
        *out = nullptr;
        for (auto goner = m_goners.begin(); at == 0 && goner != m_goners.end(); ++goner) {
            at = is_at(*goner, place);
            *out = at == 1 ? &*goner : nullptr;
        }
        if (at == 1 && place.there == NamedPlace::There::No && has_twin(**out)) {
            at = -1;
            *out = nullptr;
        }
        m_found[&place] = std::make_pair(at >= 0, *out);
        return at >= 0;
    }

  private:
    /* Whether another one is called as @p goner but for the case of letters: which of them is meant, when neither is
       there, nobody can tell. */
    bool
    has_twin(const Goner& goner) const {
        return std::any_of(m_goners.begin(), m_goners.end(), [&goner](const Goner& other) {
            return other.entry.seen.file.object.kind == 0 && other.name != goner.name
                   && dsd_strcasecmp(other.name.c_str(), goner.name.c_str()) == 0;
        });
    }

    const std::vector<Goner>& m_goners;
    std::map<const NamedPlace*, std::pair<bool, const Goner*>> m_found;
};

/* ---- Who names them ---- */

/* Ends the site of @p system, as when its file goes. A place that is no site's stays with it otherwise. */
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

/* Whether the system @p uid has a site that ends when the file @p goner in its field @p key goes. */
bool
has_site_of(const Loaded& now, const Text& uid, const Text& key, const Goner& goner) {
    /* The user's own talkgroup list says nothing about a site. Of one that has no record any more nobody knows. */
    const Row* const row = find_row(now.at(Store::Systems).stored.rows, Store::Systems, uid);
    if (row == nullptr
        || (key == u"groupCsvPath" && goner.entry.state != DSD_APP_IMPORT_NO_RECORD
            && goner.entry.record.rr.sid <= 0)) {
        return false;
    }
    Fields ended = row->fields;
    end_site(&ended);
    return ended != row->fields;
}

/* @p naming of the import @p goner, null when it may be of any. */
FileUser
user_of(const Loaded& now, const Naming& naming, const Goner* goner) {
    FileUser out;
    out.store = naming.store;
    out.uid = naming.uid;
    out.name = naming.name;
    out.key = naming.key;
    out.through = naming.through;
    if (goner != nullptr) {
        out.file = goner->entry.path;
        out.can_let_go = naming.store != Store::Profiles && naming.through.empty()
                         && goner->entry.state != DSD_APP_IMPORT_UNREADABLE;
        out.ends_site =
            out.can_let_go && naming.store == Store::Systems && has_site_of(now, naming.uid, naming.key, *goner);
    }
    return out;
}

std::vector<FileUser>
find_users(const Loaded& now, Removal* removal) {
    std::vector<FileUser> out;
    Finder finder(removal->goners);
    removal->namings.read(
        now,
        [&finder](const NamedPlace& list) {
            const Goner* goner = nullptr;
            return finder.find(list, &goner) && goner != nullptr;
        },
        [&](const Naming& naming) {
            const Goner* goner = nullptr;
            const bool told = finder.find(*naming.place, &goner);
            if (!told || goner != nullptr) {
                out.push_back(user_of(now, naming, goner));
            }
        });
    return out;
}

bool
same_user(const FileUser& a, const FileUser& b) {
    const bool same = a.store == b.store && a.uid == b.uid && a.key == b.key && a.file == b.file;
    return same && a.through == b.through && a.ends_site == b.ends_site && a.can_let_go == b.can_let_go;
}

/* The stores without the names that @p users, all of whom can let go, have for the files. They are in the order of the
   rows. */
std::vector<Change::Write>
let_go(const Loaded& now, const std::vector<FileUser>& users) {
    std::vector<Change::Write> out;
    auto user = users.begin();
    for (const Store store : {Store::Systems, Store::ScanLists}) {
        Change::Write write = {store, now.at(store).stored.rows};
        const auto first = user;
        for (Row& row : write.rows) {
            Fields fields = row.fields;
            bool ends = false;
            const auto before = user;
            for (; user != users.end() && user->store == store && user->uid == row.uid; ++user) {
                fields[user->key] = text_json(Text());
                if (user->key == u"targetsCsvPath") {
                    fields[u"isDraft"] = flag_json(true);
                }
                ends = ends || user->ends_site;
            }
            if (ends) {
                end_site(&fields);
            }
            if (user != before) {
                settle(store, row.fields, fields, &fields);
                row.fields = std::move(fields);
            }
        }
        if (user != first) {
            out.push_back(std::move(write));
        }
    }
    return out;
}

/* ---- With the lock ---- */

std::string
bundle_path(const Goner& goner) {
    return std::string(dsd_managed_config_dir()) + "/" + kBundles + goner.bundle;
}

/* Whether a session uses one of @p goners, or a file of the bundle it takes. */
bool
are_used(const std::vector<Goner>& goners) {
    std::vector<std::string> names;
    for (const Goner& goner : goners) {
        names.emplace_back(goner.entry.path);
        if (goner.with_bundle) {
            names.push_back(bundle_path(goner));
        }
    }
    std::vector<const char*> paths;
    std::transform(names.begin(), names.end(), std::back_inserter(paths),
                   [](const std::string& name) { return name.c_str(); });
    return dsd_managed_in_use(paths.data(), paths.size()) != 0;
}

bool
is_used(const Goner& goner) {
    return are_used(std::vector<Goner>(1, goner));
}

/* Has the change take @p goner away, if there is something of it. A bundle that stays or is not there is not named: two
   that have it would be in each other's way. */
dsd_app_import_outcome
add_goner(const Goner& goner, dsd_app_import_change* change) {
    if (goner.entry.state == DSD_APP_IMPORT_NO_RECORD) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    if (goner.with_bundle || goner.bundle.empty()) {
        return dsd_app_import_take_away_entry(change, &goner.entry);
    }
    dsd_app_import_seen alone = goner.entry.seen;
    alone.bundle = dsd_file_object_t();
    return dsd_app_import_take_away(change, goner.entry.path, &alone, nullptr);
}

/* Whether @p goner is still what it was. Its record is not read again for that. */
bool
is_as_seen(const Goner& goner) {
    dsd_app_import_seen now;
    const std::string bundle = goner.bundle.empty() ? std::string() : bundle_path(goner);
    const int told = dsd_app_import_look(goner.entry.path, bundle.empty() ? nullptr : bundle.c_str(), &now);
    return (told == 0 || goner.entry.state == DSD_APP_IMPORT_UNREADABLE) && same_seen(now, goner.entry.seen);
}

/* Whether everything is still as it was when the removal was worked out, with the change ready. */
Status
is_ready(Removal* removal) {
    std::vector<std::string>& files = removal->out.files;
    for (const Goner& goner : removal->goners) {
        if (!is_as_seen(goner)) {
            files.emplace_back(goner.entry.path);
        }
    }
    if (!files.empty()) {
        return Status::FileChanged;
    }
    if (!removal->namings.lists_same() || !removal->change) {
        return Status::Busy;
    }
    if (are_used(removal->goners)) {
        const auto used = std::find_if(removal->goners.begin(), removal->goners.end(), is_used);
        if (used != removal->goners.end()) { /* it says who */
            files.emplace_back(used->entry.path);
        }
        return Status::InUse;
    }
    for (const Goner& goner : removal->goners) {
        const dsd_app_import_outcome added = add_goner(goner, removal->change.get());
        if (added != DSD_APP_IMPORT_CHANGE_DONE) {
            if (added == DSD_APP_IMPORT_CHANGE_CHANGED) {
                files.emplace_back(goner.entry.path);
            }
            return added == DSD_APP_IMPORT_CHANGE_CHANGED ? Status::FileChanged : Status::Failed;
        }
    }
    return Status::Ok;
}

/* Takes all that was added away, or nothing. */
bool
take_all(Removal* removal) {
    (void)do_step(FileStep::Remove, removal->goners.front().name, []() { return true; });
    return dsd_app_import_commit_locked(removal->change.get(), &removal->out.left) == DSD_APP_IMPORT_CHANGE_DONE;
}

/* ---- The changes ---- */

bool
all_whole(const Loaded& now) {
    const Store stores[] = {Store::Systems, Store::ScanLists, Store::Profiles};
    return std::all_of(std::begin(stores), std::end(stores),
                       [&now](Store store) { return now.at(store).stored.state == StoredRows::State::Whole; });
}

/* Has a change begun, when this program has a slot: without one the commit says so. */
bool
begin_change(Removal* removal) {
    removal->change.reset();
    if (dsd_managed_take_slot(removal->deadline_ns) == 0) {
        return true;
    }
    removal->change.reset(dsd_app_import_change_new(), dsd_app_import_change_free);
    return removal->change != nullptr;
}

/* The picked imports as they are now, and what goes with them. */
Status
look_at_picked(Removal* removal) {
    std::vector<Goner>& goners = removal->goners;
    for (const dsd_app_import_entry& picked : removal->picked) {
        if (dsd_managed_place_of(picked.path, 0) != DSD_MANAGED_IMPORT) {
            LOG_ERROR("Library: what is no imported file is not removed\n");
            return Status::Failed;
        }
        dsd_app_import_entry now;
        (void)dsd_app_import_read(picked.path, &now);
        if (!same_seen(now.seen, picked.seen)) {
            removal->out.files.emplace_back(picked.path);
        } else if (now.state == DSD_APP_IMPORT_NO_RECORD && now.seen.file.object.kind != 0) {
            LOG_ERROR("Library: %s has no record: it is the user's own, and is not removed\n", picked.path);
            return Status::Failed;
        }
        goners.push_back(goner_of(now));
    }
    if (!removal->out.files.empty()) {
        return Status::FileChanged;
    }
    if (std::none_of(goners.begin(), goners.end(), has_bundle)) {
        return Status::Ok;
    }
    ImportList all;
    const Status read = all.read();
    if (read != Status::Ok) {
        return read;
    }
    const bool told = std::all_of(goners.begin(), goners.end(), [&all](Goner& goner) {
        goner.with_bundle = takes_bundle(all, goner);
        return !goner.with_bundle || read_objects(bundle_path(goner), &goner.inside);
    });
    if (!told) {
        LOG_ERROR("Library: a bundle cannot be read, so nobody knows who names a file in it\n");
    }
    return told ? Status::Ok : Status::CannotRead;
}

/* What goes and who names it. Not while another program is in the middle of a change, which it can take back: a list
   that is read then could look afterwards as if it had never been another one. */
Status
look_at_all(const Loaded& now, Removal* removal) {
    dsd_file_lock* taken = nullptr;
    const dsd_managed_status locked = dsd_managed_lock(1, removal->deadline_ns, &taken);
    const std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)> lock(taken, dsd_file_lock_release);
    if (locked != DSD_MANAGED_OK) {
        return locked == DSD_MANAGED_BUSY ? Status::Busy : Status::CannotRead;
    }
    const Status looked = look_at_picked(removal);
    if (looked == Status::Ok) {
        removal->out.users = find_users(now, removal);
        removal->asked = true;
    }
    return looked;
}

Change
picked_removed(const Loaded& now, const std::shared_ptr<Removal>& removal) {
    removal->goners.clear();
    removal->asked = false;
    removal->begun = false;
    removal->namings = Namings();
    removal->out = Removed();
    if (!all_whole(now)) {
        return only(Status::CannotRead); /* who knows what it names */
    }
    const Status looked = look_at_all(now, removal.get());
    if (looked != Status::Ok) {
        return only(looked);
    }
    const std::vector<FileUser>& users = removal->out.users;
    const std::vector<FileUser>& may_lose = removal->may_lose;
    const bool agreed = std::all_of(users.begin(), users.end(), [&may_lose](const FileUser& user) {
        return user.can_let_go && std::any_of(may_lose.begin(), may_lose.end(), [&user](const FileUser& known) {
                   return same_user(known, user);
               });
    });
    if (removal->only_asked || removal->goners.empty()) {
        return only(Status::Ok);
    }
    if (!agreed) {
        return only(Status::InUse);
    }
    if (!begin_change(removal.get())) {
        return only(Status::Failed);
    }
    Change out = only(Status::Ok);
    out.writes = let_go(now, users);
    out.condition = [removal](Saved* saved) {
        saved->status = is_ready(removal.get());
        if (saved->status == Status::InUse) {
            removal->out.users.clear(); /* it is a session */
        }
        removal->begun = saved->status == Status::Ok;
        return saved->status == Status::Ok;
    };
    out.finish = [removal]() { return take_all(removal.get()); };
    return out;
}

/* Takes away the records of @p left, whose file was gone, that are still as they were and that no session uses; with
   the lock. */
bool
take_left(const std::vector<Goner>& left, dsd_app_import_change* change) {
    const bool used = are_used(left);
    for (const Goner& goner : left) {
        dsd_app_import_entry now;
        const bool gone = dsd_app_import_read(goner.entry.path, &now) == DSD_APP_IMPORT_FILE_GONE;
        if (!gone || !same_seen(now.seen, goner.entry.seen) || (used && is_used(goner))) {
            continue;
        }
        if (add_goner(goner, change) != DSD_APP_IMPORT_CHANGE_DONE) {
            return false;
        }
    }
    return dsd_app_import_commit_locked(change, nullptr) == DSD_APP_IMPORT_CHANGE_DONE;
}

/* The records that may go: none whose bundle is there, for who names a file in that is not asked here, no two whose
   names differ in the case of letters alone, which no change takes, and no more than kMostLeft. Those are for the next
   time. */
std::vector<Goner>
find_left(const ImportList& all) {
    std::vector<Goner> out;
    for (const dsd_app_import_entry* entry = all.gone(); entry != all.end(); ++entry) {
        const auto is_twin = [entry](const Goner& goner) { return dsd_strcasecmp(goner.entry.path, entry->path) == 0; };
        if (entry->seen.bundle.kind == 0 && std::none_of(out.begin(), out.end(), is_twin)) {
            out.push_back(goner_of(*entry));
        }
    }
    return out;
}

/* Why nothing of the imports is changed on this thread, or by this program; Ok when it can be. */
Status
may_remove() {
    if (dsd_managed_is_decoding() != 0) {
        LOG_ERROR("Library: no import is removed by the thread that decodes\n");
        return Status::Failed;
    }
    const dsd_managed_mode mode = dsd_managed_current_mode();
    return mode == DSD_MANAGED_SHARED     ? Status::Ok
           : mode == DSD_MANAGED_UNSHARED ? Status::NotShared
                                          : Status::ReadOnly;
}

/* What is certain without another look at a removal that was not finished: any store may be another one by now, once
   that was begun with. Asks for no memory. */
Removed
left_at_most(Removal* removal) {
    Removed out = std::move(removal->out);
    if (!removal->asked) {
        out.users = std::move(removal->may_lose); /* it was not found out who else */
    }
    out.let_go = removal->begun && !out.users.empty();
    out.files = std::move(removal->paths);
    return out;
}

/* Whether a file or a record is at the place of the import @p path. */
bool
is_there(const std::string& path) {
    return dsd_path_exists_nofollow(path.c_str()) != 0 || dsd_path_exists_nofollow((path + ".rr").c_str()) != 0;
}

/* Says in @p out, left_at_most(), what is left of @p picked, now that @p now names them. */
void
say_what_is_left(const std::vector<dsd_app_import_entry>& picked, const Removed& now, Removed* out) {
    std::vector<std::string> files;
    for (const dsd_app_import_entry& entry : picked) {
        const std::string path = entry.path;
        if (is_there(path) || std::any_of(now.users.begin(), now.users.end(), [&path](const FileUser& user) {
                return user.file == path;
            })) {
            files.push_back(path);
        }
    }
    const auto is_gone = [&now](const FileUser& user) {
        return std::none_of(now.users.begin(), now.users.end(), [&user](const FileUser& u) {
            return u.store == user.store && u.uid == user.uid && u.key == user.key && u.file == user.file;
        });
    };
    out->let_go = out->let_go && std::any_of(out->users.begin(), out->users.end(), is_gone);
    out->files = std::move(files);
    out->users = now.users;
}

/* Library::users_of(), with the time that is left. */
Removed
ask_users(Loaded* loaded, const std::vector<dsd_app_import_entry>& files, std::uint64_t deadline_ns) {
    const std::shared_ptr<Removal> removal = std::make_shared<Removal>();
    removal->picked = files;
    removal->only_asked = true;
    removal->deadline_ns = deadline_ns;
    const Saved asked =
        commit(loaded, deadline_ns, nullptr, [&removal](const Loaded& now) { return picked_removed(now, removal); });
    Removed out = std::move(removal->out);
    out.status = asked.status;
    out.mark = loaded->mark;
    return out;
}

/* Takes those out of @p left that somebody names: their records say whose file it was. */
Status
leave_named(Loaded* loaded, std::uint64_t deadline_ns, std::vector<Goner>* left) {
    std::vector<dsd_app_import_entry> files;
    std::transform(left->begin(), left->end(), std::back_inserter(files),
                   [](const Goner& goner) { return goner.entry; });
    const Removed asked = ask_users(loaded, files, deadline_ns);
    const auto any = [&asked](const std::string& path) {
        return std::any_of(asked.users.begin(), asked.users.end(),
                           [&path](const FileUser& user) { return user.file == path; });
    };
    if (asked.status != Status::Ok || any(std::string())) { /* one that nobody can place may be any of them */
        return asked.status == Status::Ok ? Status::InUse : asked.status;
    }
    left->erase(
        std::remove_if(left->begin(), left->end(), [&any](const Goner& goner) { return any(goner.entry.path); }),
        left->end());
    return Status::Ok;
}

Status
remove_left(Loaded* loaded, std::uint64_t deadline_ns) {
    const Status may = may_remove();
    ImportList all;
    const Status read = may == Status::Ok ? all.read() : may;
    if (read != Status::Ok || all.gone() == all.end()) {
        return read;
    }
    std::vector<Goner> left = find_left(all);
    const Status told = left.empty() ? Status::Ok : leave_named(loaded, deadline_ns, &left);
    if (told != Status::Ok || left.empty()) {
        return told;
    }
    left.erase(left.begin() + static_cast<std::ptrdiff_t>(std::min(left.size(), kMostLeft)), left.end());
    if (dsd_managed_take_slot(deadline_ns) == 0) {
        LOG_ERROR("Library: no record of an import is removed: this program is %s\n", dsd_managed_refusal());
        return Status::ReadOnly;
    }
    const std::unique_ptr<dsd_app_import_change, decltype(&dsd_app_import_change_free)> change(
        dsd_app_import_change_new(), dsd_app_import_change_free);
    if (!change) {
        return Status::Failed;
    }
    dsd_file_lock* taken = nullptr;
    (void)do_step(FileStep::Lock, left.front().name, []() { return true; });
    const dsd_managed_status locked = dsd_managed_lock(0, deadline_ns, &taken);
    const std::unique_ptr<dsd_file_lock, decltype(&dsd_file_lock_release)> lock(taken, dsd_file_lock_release);
    if (locked != DSD_MANAGED_OK) {
        return locked == DSD_MANAGED_BUSY ? Status::Busy : Status::Failed;
    }
    return take_left(left, change.get()) ? Status::Ok : Status::Failed;
}

} // namespace

Removed
Library::users_of(const std::vector<dsd_app_import_entry>& files) {
    Removed out;
    out.status = may_remove();
    if (out.status == Status::ReadOnly) {
        out.status = Status::Ok; /* it can be read all the same */
    }
    if (out.status != Status::Ok) {
        return out;
    }
    const Saved asked = guarded([&]() {
        Saved done;
        out = ask_users(m_loaded.get(), files, deadline_in(m_wait_ms));
        done.status = out.status;
        return done;
    });
    out.status = asked.status;
    return out;
}

Removed
Library::remove_files(const std::string& from, const std::vector<dsd_app_import_entry>& files,
                      const std::vector<FileUser>& may_lose) {
    Removed out;
    out.status = may_remove();
    if (out.status != Status::Ok) {
        return out;
    }
    const std::uint64_t until = deadline_in(m_wait_ms);
    std::shared_ptr<Removal> removal;
    std::string asked;
    const Saved done = guarded([&]() {
        asked = from; /* it can be mark(), which is replaced here */
        removal = std::make_shared<Removal>();
        removal->picked = files;
        removal->may_lose = may_lose;
        std::vector<std::string> paths;
        std::transform(files.begin(), files.end(), std::back_inserter(paths),
                       [](const dsd_app_import_entry& entry) { return std::string(entry.path); });
        removal->paths = std::move(paths); /* all or none */
        removal->deadline_ns = until;
        return commit(m_loaded.get(), until, &asked,
                      [&removal](const Loaded& now) { return picked_removed(now, removal); });
    });
    const Status status = done.status;
    const bool unfinished = status == Status::Failed || status == Status::MaybeSaved;
    if (removal) {
        out = unfinished ? left_at_most(removal.get()) : std::move(removal->out);
    }
    if (unfinished) {
        (void)guarded([&]() {
            std::vector<dsd_app_import_entry> picked = files;
            for (dsd_app_import_entry& entry : picked) {
                const std::string path = entry.path;
                (void)dsd_app_import_read(path.c_str(), &entry);
            }
            const Removed now = ask_users(m_loaded.get(), picked, until);
            if (now.status == Status::Ok && now.mark == asked) {
                say_what_is_left(picked, now, &out);
            }
            return Saved();
        });
    } else if (status != Status::InUse) {
        out.users.clear();
    }
    out.status = status;
    out.mark = std::move(asked);
    if (status == Status::Ok) {
        (void)guarded([&]() {
            for (const dsd_app_import_entry& entry : files) {
                const std::string path = entry.path;
                if (is_there(path)) {
                    out.files.push_back(path);
                }
            }
            return Saved();
        });
    }
    return out;
}

Status
Library::remove_left_records() {
    const std::uint64_t until = deadline_in(m_wait_ms);
    const Saved done = guarded([this, until]() {
        Saved out;
        out.status = remove_left(m_loaded.get(), until);
        return out;
    });
    return done.status;
}

Status
Library::add_names(dsd_app_import_names* names) const {
    const Saved noted = guarded([&]() {
        std::vector<NamedFile> files;
        for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
            for (const Row& row : rows(store)) {
                const std::vector<NamedFile> named = files_of(store, row.fields);
                files.insert(files.end(), named.begin(), named.end());
            }
        }
        Saved out;
        const bool all = std::all_of(files.begin(), files.end(), [names](const NamedFile& file) {
            return dsd_app_import_names_add(names, dsd_session::c_text(file.path).c_str()) == 0;
        });
        out.status = all ? Status::Ok : Status::Failed;
        return out;
    });
    return noted.status == Status::Ok && !all_whole(*m_loaded) ? Status::CannotRead : noted.status;
}

} // namespace dsd_library
