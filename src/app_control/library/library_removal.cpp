// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/*
 * Imports that go, with their records and bundles: those the user picked, and what is left of others.
 *
 * Who names them is worked out on the rows before the lock is asked for, as every change is (library_commit.h), and so
 * is whose a bundle is. With the lock each import is looked at again, and each list that was read; then the stores are
 * put in place, and then the files go in one change of <dsd-neo/app_control/import_change.h>.
 *
 * That another record has a bundle is seen before the lock alone. No program makes a second record for one
 * (dsd_app_import_put_record()): a copy made by hand has it, and a hand asks for no lock.
 */

#include <dsd-neo/app_control/library.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/log.h>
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
constexpr std::size_t kBundlesLength = sizeof kBundles - 1;

/* ---- What goes ---- */

/* An import that is to go. */
struct Goner {
    enum class Takes {
        /* It lies in a bundle that another one takes, or there is nothing of it. */
        Nothing,
        Itself,
        WithBundle
    };

    dsd_app_import_entry entry = {};
    /* Below the config folder. */
    std::string name;
    /* The id of its bundle; empty for none. */
    std::string bundle;
    /* It lies in that. */
    bool inside = false;
    /* Another record, that stays, has the bundle. */
    bool shared = false;
    Takes takes = Takes::Itself;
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
    bool only_asked = false;
    std::uint64_t deadline_ns = 0;

    /* What follows is made anew for each try. */
    std::vector<Goner> goners;
    std::unique_ptr<Namings> namings;
    std::shared_ptr<dsd_app_import_change> change;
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
import_name(const char* path, bool* untold) {
    char name[2 * DSD_APP_IMPORT_PATH_MAX] = "";
    *untold = dsd_managed_import_name(path, name, sizeof name) == DSD_MANAGED_UNTOLD;
    return name;
}

/* The id of the bundle that @p name, below the config folder, lies in; empty for none. */
std::string
bundle_around(const std::string& name) {
    const std::size_t end =
        name.compare(0, kBundlesLength, kBundles) == 0 ? name.find('/', kBundlesLength) : std::string::npos;
    return end != std::string::npos ? name.substr(kBundlesLength, end - kBundlesLength) : std::string();
}

/* An id has letters of ASCII alone, whose case some file systems do not tell apart. */
bool
same_id(const std::string& a, const std::string& b) {
    return !a.empty() && dsd_strcasecmp(a.c_str(), b.c_str()) == 0;
}

Goner
goner_of(const dsd_app_import_entry& entry) {
    Goner out;
    bool untold = false;
    out.entry = entry;
    out.name = import_name(entry.path, &untold);
    out.bundle = bundle_around(out.name);
    out.inside = !out.bundle.empty();
    out.bundle = out.inside ? out.bundle : std::string(entry.record.bundle);
    out.takes = entry.state == DSD_APP_IMPORT_NO_RECORD ? Goner::Takes::Nothing : Goner::Takes::Itself;
    return out;
}

/* Whether the bundle of @p goner is anybody's guess: its record was not understood, and it lies in none. */
bool
hides_bundle(const Goner& goner) {
    return goner.entry.state == DSD_APP_IMPORT_UNREADABLE && !goner.inside && goner.entry.record.rr.kind[0] == '\0';
}

/* The imports of @p all that are not among @p goners. */
std::vector<Goner>
others_than(const std::vector<Goner>& goners, const ImportList& all) {
    std::vector<Goner> out;
    for (const dsd_app_import_entry& entry : all) {
        const bool goes = std::any_of(goners.begin(), goners.end(), [&entry](const Goner& goner) {
            return dsd_file_object_same(&goner.entry.seen.record.object, &entry.seen.record.object) == 1;
        });
        if (!goes) {
            out.push_back(goner_of(entry));
        }
    }
    return out;
}

/* Settles which of @p goners takes a bundle along: the last that has it, or the one that lies in it, whose folder takes
   the others in it along. @return Those that stay and may have any bundle. */
std::vector<std::string>
settle_bundles(const ImportList& all, std::vector<Goner>* goners) {
    const std::vector<Goner> others = others_than(*goners, all);
    std::map<std::string, Goner*> takers;
    for (Goner& goner : *goners) {
        goner.shared = std::any_of(others.begin(), others.end(),
                                   [&goner](const Goner& other) { return same_id(goner.bundle, other.bundle); });
        if (goner.bundle.empty() || goner.shared || goner.takes == Goner::Takes::Nothing) {
            continue;
        }
        Goner*& taker = takers[goner.bundle];
        taker = taker == nullptr || goner.inside || !taker->inside ? &goner : taker;
    }
    for (Goner& goner : *goners) {
        const auto taker = takers.find(goner.bundle);
        if (taker != takers.end()) {
            goner.takes = taker->second == &goner ? Goner::Takes::WithBundle
                          : goner.inside          ? Goner::Takes::Nothing
                                                  : goner.takes;
        }
    }
    std::vector<std::string> hidden;
    for (const Goner& other : others) {
        if (hides_bundle(other)) {
            hidden.emplace_back(other.entry.path);
        }
    }
    return hidden;
}

/* Which of @p goners, or a file of the bundle it takes, is at @p place: null for none. False when nobody can tell. */
bool
find_goner(const std::vector<Goner>& goners, const NamedPlace& place, const Goner** out) {
    *out = nullptr;
    if (place.there == NamedPlace::There::Unknown) {
        return false;
    }
    bool by_name = false;
    for (const Goner& goner : goners) {
        const dsd_file_object_t& file = goner.entry.seen.file.object;
        const int same = file.kind != 0 && place.object.kind != 0 ? dsd_file_object_same(&file, &place.object) : 0;
        if (same != 0) {
            *out = &goner;
            return same == 1;
        }
        by_name = by_name || file.kind == 0 || goner.takes == Goner::Takes::WithBundle;
    }
    if (!by_name) {
        return true;
    }
    bool untold = false;
    const std::string name = import_name(place.path.c_str(), &untold);
    const std::string around = bundle_around(name);
    const auto goner = std::find_if(goners.begin(), goners.end(), [&name, &around](const Goner& g) {
        return (g.entry.seen.file.object.kind == 0 && !name.empty() && g.name == name)
               || (g.takes == Goner::Takes::WithBundle && same_id(around, g.bundle));
    });
    *out = goner != goners.end() ? &*goner : nullptr;
    return !untold;
}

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

std::vector<FileUser>
find_users(const Loaded& now, const Removal& removal, const std::vector<std::string>& hidden) {
    std::vector<FileUser> out;
    for (const Naming& naming : removal.namings->all()) {
        const Goner* goner = nullptr;
        const bool told = find_goner(removal.goners, naming.place, &goner);
        if (told && goner == nullptr) {
            continue;
        }
        FileUser user;
        user.store = naming.store;
        user.uid = naming.uid;
        user.key = naming.key;
        user.through = naming.through;
        if (told) {
            user.file = goner->entry.path;
            user.can_let_go = naming.store != Store::Profiles && naming.through.empty()
                              && goner->entry.state != DSD_APP_IMPORT_UNREADABLE;
            user.ends_site =
                user.can_let_go && naming.store == Store::Systems && has_site_of(now, naming.uid, naming.key, *goner);
        }
        out.push_back(user);
    }
    for (const Goner& goner : removal.goners) {
        if (goner.takes == Goner::Takes::WithBundle && goner.entry.seen.bundle.kind != 0) {
            std::transform(hidden.begin(), hidden.end(), std::back_inserter(out), [&goner](const std::string& path) {
                FileUser user;
                user.file = goner.entry.path;
                user.through = path;
                return user;
            });
        }
    }
    return out;
}

bool
same_user(const FileUser& a, const FileUser& b) {
    return a.store == b.store && a.uid == b.uid && a.key == b.key && a.file == b.file && a.ends_site == b.ends_site;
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
        if (goner.takes == Goner::Takes::WithBundle) {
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

/* Has the change take @p goner away. */
dsd_app_import_outcome
add_goner(const Goner& goner, dsd_app_import_change* change) {
    if (goner.takes == Goner::Takes::Nothing) {
        return DSD_APP_IMPORT_CHANGE_DONE;
    }
    if (goner.takes == Goner::Takes::WithBundle || goner.bundle.empty()) {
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
    if (!removal->namings->lists_same() || !removal->change) {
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

/* Takes all files away, or none. */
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

void
read_namings(const Loaded& now, Removal* removal) {
    const std::vector<Goner>& goners = removal->goners;
    removal->namings.reset(new Namings(now, [&goners](const NamedPlace& list) {
        const Goner* goner = nullptr;
        return find_goner(goners, list, &goner) && goner != nullptr;
    }));
}

/* The picked imports as they are now, and which of them has a bundle that goes with it. */
Status
look_at_picked(Removal* removal, std::vector<std::string>* hidden) {
    bool bundles = false;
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
        removal->goners.push_back(goner_of(now));
        bundles = bundles || !removal->goners.back().bundle.empty();
    }
    if (!removal->out.files.empty()) {
        return Status::FileChanged;
    }
    ImportList all;
    const Status read = bundles ? all.read() : Status::Ok;
    if (bundles && read == Status::Ok) {
        *hidden = settle_bundles(all, &removal->goners);
    }
    return read;
}

Change
picked_removed(const Loaded& now, const std::shared_ptr<Removal>& removal) {
    removal->goners.clear();
    removal->out = Removed();
    if (!all_whole(now)) {
        return only(Status::CannotRead); /* who knows what it names */
    }
    std::vector<std::string> hidden;
    const Status looked = look_at_picked(removal.get(), &hidden);
    if (looked != Status::Ok) {
        return only(looked);
    }
    read_namings(now, removal.get());
    std::vector<FileUser>& users = removal->out.users;
    users = find_users(now, *removal, hidden);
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
        if (saved->status != Status::Ok) {
            removal->out.users.clear();
        }
        return saved->status == Status::Ok;
    };
    out.finish = [removal]() { return take_all(removal.get()); };
    return out;
}

/* Whether @p a and @p b differ in the case of letters at most: a change takes no two such. */
bool
same_name(const Goner& a, const Goner& b) {
    return dsd_strcasecmp(a.name.c_str(), b.name.c_str()) == 0;
}

/* Which records of imports whose file is gone can go, in @p removal. */
void
find_left(const Loaded& now, const ImportList& all, Removal* removal) {
    std::vector<Goner>& goners = removal->goners;
    std::transform(all.gone(), all.end(), std::back_inserter(goners), goner_of);
    const std::vector<std::string> hidden = settle_bundles(all, &goners);
    const auto has_bundle = [](const Goner& goner) {
        return !goner.bundle.empty() && goner.entry.seen.bundle.kind != 0;
    };
    const bool asks = std::any_of(goners.begin(), goners.end(), has_bundle);
    const bool can_tell = all_whole(now) && hidden.empty();
    std::vector<std::string> named;
    if (asks && can_tell) {
        read_namings(now, removal);
        for (const dsd_app_import_entry& entry : all) { /* nobody is asked, so a list that no record names counts too */
            const std::string kind = entry.record.rr.kind;
            if (kind == "chan" || kind == "targets") {
                removal->namings->add_list(entry.path, kind == "chan");
            }
        }
        const std::vector<FileUser> users = find_users(now, *removal, hidden);
        std::transform(users.begin(), users.end(), std::back_inserter(named),
                       [](const FileUser& user) { return user.file; });
    }
    const auto stays = [&](const Goner& goner) {
        return has_bundle(goner)
               && (!can_tell || goner.shared || std::any_of(named.begin(), named.end(), [&goner](const std::string& f) {
                      return f.empty() || f == goner.entry.path;
                  }));
    };
    goners.erase(std::remove_if(goners.begin(), goners.end(), stays), goners.end());
    /* The list has them in the order of their paths, where such need not be neighbours. */
    std::sort(goners.begin(), goners.end(), [](const Goner& a, const Goner& b) {
        const int order = dsd_strcasecmp(a.name.c_str(), b.name.c_str());
        return order != 0 ? order < 0 : a.name < b.name;
    });
    goners.erase(std::unique(goners.begin(), goners.end(), same_name), goners.end());
}

/* Takes those away that are still left and that no session uses. */
bool
take_left(Removal* removal) {
    if (!removal->change || (removal->namings && !removal->namings->lists_same())) {
        return true; /* the next time */
    }
    for (const Goner& goner : removal->goners) {
        dsd_app_import_entry now;
        const bool left = dsd_app_import_read(goner.entry.path, &now) == DSD_APP_IMPORT_FILE_GONE
                          && same_seen(now.seen, goner.entry.seen);
        if (left && !is_used(goner) && add_goner(goner, removal->change.get()) != DSD_APP_IMPORT_CHANGE_DONE) {
            return false;
        }
    }
    return take_all(removal);
}

Change
left_removed(const Loaded& now, const std::shared_ptr<Removal>& removal) {
    ImportList all;
    removal->goners.clear();
    removal->namings.reset();
    const Status read = all.read();
    if (read != Status::Ok) {
        return only(read);
    }
    find_left(now, all, removal.get());
    if (removal->goners.empty()) {
        return only(Status::Ok);
    }
    if (!begin_change(removal.get())) {
        return only(Status::Failed);
    }
    Change out = only(Status::Ok);
    out.finish = [removal]() { return take_left(removal.get()); };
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

Status
remove_left(Loaded* loaded, std::uint64_t deadline_ns) {
    const Status may = may_remove();
    if (may != Status::Ok) {
        return may;
    }
    const Saved done = guarded([&]() {
        const std::shared_ptr<Removal> removal = std::make_shared<Removal>();
        removal->deadline_ns = deadline_ns;
        return commit(loaded, deadline_ns, nullptr,
                      [&removal](const Loaded& now) { return left_removed(now, removal); });
    });
    return done.status;
}

/* What came of a removal that was not finished, on the rows as they are stored now. */
void
say_what_is_left(const Loaded& now, Removal* removal) {
    std::vector<FileUser>& users = removal->out.users;
    const std::size_t before = users.size();
    users.erase(std::remove_if(users.begin(), users.end(),
                               [&now](const FileUser& user) {
                                   const Row* const row =
                                       find_row(now.at(user.store).stored.rows, user.store, user.uid);
                                   return row == nullptr || text_of(value_in(row->fields, user.key.c_str())).empty();
                               }),
                users.end());
    removal->out.let_go = users.size() != before;
    removal->out.files.clear();
    for (const dsd_app_import_entry& picked : removal->picked) {
        const std::string path = picked.path;
        if (dsd_path_exists_nofollow(path.c_str()) != 0 || dsd_path_exists_nofollow((path + ".rr").c_str()) != 0) {
            removal->out.files.push_back(path);
        }
    }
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
    const Saved saved = guarded([&]() {
        const std::shared_ptr<Removal> removal = std::make_shared<Removal>();
        removal->picked = files;
        removal->only_asked = true;
        const Saved asked = commit(m_loaded.get(), deadline_in(m_wait_ms), nullptr,
                                   [&removal](const Loaded& now) { return picked_removed(now, removal); });
        out = std::move(removal->out);
        return asked;
    });
    out.status = saved.status;
    return out;
}

Removed
Library::remove_files(const std::vector<dsd_app_import_entry>& files, const std::vector<FileUser>& may_lose) {
    Removed out;
    out.status = may_remove();
    if (out.status != Status::Ok) {
        return out;
    }
    const std::uint64_t until = deadline_in(m_wait_ms);
    std::shared_ptr<Removal> removal;
    const Saved done = guarded([&]() {
        removal = std::make_shared<Removal>();
        removal->picked = files;
        removal->may_lose = may_lose;
        removal->deadline_ns = until;
        return commit(m_loaded.get(), until, nullptr,
                      [&removal](const Loaded& now) { return picked_removed(now, removal); });
    });
    const Status status = done.status;
    (void)guarded([&]() {
        if (removal && (status == Status::Failed || status == Status::MaybeSaved)) {
            say_what_is_left(*m_loaded, removal.get());
        } else if (removal && status != Status::InUse) {
            removal->out.users.clear();
        }
        return Saved();
    });
    if (removal) {
        out = std::move(removal->out);
    }
    out.status = status;
    if (status == Status::Ok) {
        (void)remove_left(m_loaded.get(), until);
    }
    return out;
}

Status
Library::remove_left_records() {
    return remove_left(m_loaded.get(), deadline_in(m_wait_ms));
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
