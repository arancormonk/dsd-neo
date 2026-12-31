// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "backup_plan.h"

#include <algorithm>
#include <cstddef>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_backup.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "backup_content.h"
#include "library_merge.h"
#include "library_references.h"
#include "stored_json.h"

namespace dsd_library {

namespace {

constexpr std::size_t kNone = static_cast<std::size_t>(-1);

/* What names something comes after it. */
constexpr Store kOrder[] = {Store::Profiles, Store::Systems, Store::ScanLists};

/* Whether the system @p fields has keys of its own: the window moves those into a decryption profile that it gives the
   system's id. */
bool
has_own_keys(const Fields& fields) {
    const StoredSystem system = read_system(fields);
    return system.profile_uid.empty() && (!system.key_type.empty() || !system.key_csv.empty());
}

/* For each of @p imports the number of the other half of its RadioReference pair, or its own when it is in none. */
std::vector<std::size_t>
other_halves(const std::vector<ImportCopy>& imports) {
    std::vector<std::size_t> out(imports.size());
    std::map<std::string, std::size_t> halves; /* by the path that both have in common, and which half */
    for (std::size_t i = 0; i < imports.size(); ++i) {
        char stem[DSD_APP_IMPORT_STEM_MAX] = "";
        int is_chan = 0;
        const std::string& file = imports[i].file;
        out[i] = i;
        if (dsd_app_import_half_of(file.c_str(), &imports[i].record.rr, &is_chan, stem, sizeof stem) != 0) {
            continue;
        }
        const std::string common = file.substr(0, file.rfind(is_chan != 0 ? " chan.csv" : " group.csv"));
        halves[common + (is_chan != 0 ? "/chan" : "/group")] = i;
        const auto other = halves.find(common + (is_chan != 0 ? "/group" : "/chan"));
        if (other != halves.end() && imports[other->second].record.rr.sid == imports[i].record.rr.sid) {
            out[i] = other->second;
            out[other->second] = i;
        }
    }
    return out;
}

class Planner {
  public:
    Planner(const Holding& backup, const Holding& here, bool replaces)
        : m_backup(backup), m_here(here), m_same(backup, here), m_replaces(replaces) {}

    Adding
    run() {
        for (const Store store : kOrder) {
            match(store);
        }
        find_imports();
        m_out.relied_on = m_same.relied_on();
        m_out.told.status = Status::Ok;
        return std::move(m_out);
    }

  private:
    /* The records here, by their numbers, that are called the same. */
    using Titles = std::map<Text, std::vector<std::size_t>>;

    /* For each record of the backup the number of the one here that answers for it, and whether another one is the
       same that answers for another. */
    struct Matches {
        std::vector<std::size_t> ours;
        std::vector<bool> any;
    };

    void match(Store store);
    Matches pair_up(Store store, const std::map<Text, std::size_t>& by_id, const Titles& by_title);
    std::set<Text> ids_in_use(Store store) const;
    std::size_t find_same(Store store, const Row& theirs, const std::vector<std::size_t>& namesakes,
                          const std::set<std::size_t>& taken, bool is_taken);
    void find_imports();
    void take_imports(const std::set<std::size_t>& wanted, bool unnamed);

    const Holding& m_backup;
    const Holding& m_here;
    SameContent m_same;
    bool m_replaces;
    std::set<std::size_t> m_used; /* the imports here that stand for one of the backup */
    Adding m_out;
};

/* The first of @p namesakes that is @p theirs, among those of @p taken or, not @p is_taken, among the others. */
std::size_t
Planner::find_same(Store store, const Row& theirs, const std::vector<std::size_t>& namesakes,
                   const std::set<std::size_t>& taken, bool is_taken) {
    const auto found = std::find_if(namesakes.begin(), namesakes.end(), [&](std::size_t i) {
        return (taken.count(i) != 0) == is_taken && m_same.records(store, theirs, m_here.of(store)[i]);
    });
    return found != namesakes.end() ? *found : kNone;
}

/* Finds what is here of @p store, one for one. The one with the same id is asked alone, and before any other: so no other
   record takes it, and what was not changed is found at once. */
Planner::Matches
Planner::pair_up(Store store, const std::map<Text, std::size_t>& by_id, const Titles& by_title) {
    const std::vector<Row>& theirs = m_backup.of(store);
    Matches out;
    out.any.resize(theirs.size());
    out.ours.resize(theirs.size(), kNone);
    std::set<std::size_t> taken;
    for (std::size_t i = 0; i < theirs.size(); ++i) {
        const auto same_id = by_id.find(theirs[i].uid);
        if (same_id != by_id.end() && m_same.records(store, theirs[i], m_here.of(store)[same_id->second])) {
            out.ours[i] = same_id->second;
            taken.insert(same_id->second);
        }
    }
    for (std::size_t i = 0; i < theirs.size(); ++i) {
        const auto namesakes = by_title.find(title_of(store, theirs[i].fields));
        if (out.ours[i] != kNone || namesakes == by_title.end()) {
            continue;
        }
        out.ours[i] = find_same(store, theirs[i], namesakes->second, taken, false);
        if (out.ours[i] != kNone) {
            taken.insert(out.ours[i]);
        } else {
            out.any[i] = find_same(store, theirs[i], namesakes->second, taken, true) != kNone;
        }
    }
    return out;
}

/* The ids that a record of @p store that comes in cannot have, in lower case: a profile's names a folder. Also those that
   a record here names although there is none: it would be another one's. */
std::set<Text>
Planner::ids_in_use(Store store) const {
    std::set<Text> out;
    const std::vector<Row>& ours = m_here.of(store);
    std::transform(ours.begin(), ours.end(), std::inserter(out, out.end()),
                   [](const Row& row) { return dsd_session::lower_ascii(row.uid); });
    /* A system with keys of its own gets a profile with its id: so one that comes in takes no id of a profile that is
       missing either. */
    const auto name = [this, store, &out](Store named, const Text& uid) {
        const bool is_missing = find_row(m_here.of(named), named, uid) == nullptr;
        if (named == store || (named == Store::Profiles && is_missing)) {
            out.insert(dsd_session::lower_ascii(uid));
        }
    };
    for (const Row& system : m_here.of(Store::Systems)) {
        const Text uid = has_own_keys(system.fields) ? system.uid : read_system(system.fields).profile_uid;
        name(Store::Profiles, uid);
    }
    for (const Row& list : m_here.of(Store::ScanLists)) {
        const StoredScanList read = read_scan_list(list.fields);
        for (const StoredScanEntry& entry : read.entries) {
            name(Store::Systems, entry.system_uid);
            name(Store::Profiles, entry.profile_uid);
        }
    }
    return out;
}

/* Says of each record of @p store whether it comes in, and gives those that do their ids. */
void
Planner::match(Store store) {
    const std::vector<Row>& theirs = m_backup.of(store);
    const std::vector<Row>& ours = m_here.of(store);
    std::map<Text, Text>& ids = m_out.ids[static_cast<std::size_t>(store)];
    Titles by_title;
    std::map<Text, std::size_t> by_id;
    for (std::size_t i = 0; i < ours.size(); ++i) {
        if (find_row(ours, store, ours[i].uid) == &ours[i]) { /* else nothing can name it */
            by_title[title_of(store, ours[i].fields)].push_back(i);
            by_id[ours[i].uid] = i;
        }
    }
    const Matches found = pair_up(store, by_id, by_title);
    std::set<Text> in_use = ids_in_use(store);
    for (std::size_t i = 0; i < theirs.size(); ++i) {
        const Text& uid = theirs[i].uid;
        if (found.ours[i] != kNone) {
            m_out.of(store).push_back(Fate::Here);
            ids[uid] = ours[found.ours[i]].uid;
            continue;
        }
        const bool has_namesake = by_title.count(title_of(store, theirs[i].fields)) != 0 || by_id.count(uid) != 0;
        m_out.of(store).push_back(has_namesake && !found.any[i] ? Fate::AddedVersion : Fate::Added);
        ids[uid] = in_use.insert(dsd_session::lower_ascii(uid)).second ? uid : new_id();
    }
}

/* Finds one here for each import of @p wanted, one for one: with @p unnamed one that nobody names, which the records that
   come in name then. Equal files first, or a list that has grown could take the place of one that is as it was. */
void
Planner::take_imports(const std::set<std::size_t>& wanted, bool unnamed) {
    std::set<std::size_t> left = wanted;
    for (const auto how : {SameContent::Match::Equal, SameContent::Match::Grown}) {
        if (m_replaces && how == SameContent::Match::Grown) {
            break;
        }
        for (auto theirs = left.begin(); theirs != left.end();) {
            std::size_t ours = 0;
            while (ours < m_here.imports.size()
                   && (m_used.count(ours) != 0 || (unnamed && m_here.imports[ours].named)
                       || m_same.imports(*theirs, ours) != how)) {
                ++ours;
            }
            if (ours == m_here.imports.size()) {
                ++theirs;
                continue;
            }
            m_used.insert(ours);
            if (unnamed) {
                m_out.imports[*theirs] = {ImportSource::From::Here, ours};
            }
            theirs = left.erase(theirs);
        }
    }
    for (const std::size_t theirs : left) {
        m_out.imports[theirs].from = ImportSource::From::Backup;
    }
}

/* Which files come in: those of the records that do, and those that no record of the backup names. Of a RadioReference
   pair both or none: the terminal knows the two by the name that they have in common. */
void
Planner::find_imports() {
    std::set<std::size_t> named;
    std::set<std::size_t> needed;
    for (const Store store : kOrder) {
        const std::vector<Row>& rows = m_backup.of(store);
        for (std::size_t i = 0; i < rows.size(); ++i) {
            for (const NamedFile& file : files_of(store, rows[i].fields)) {
                const auto place = m_backup.places.find(file.path);
                if (place != m_backup.places.end()) {
                    named.insert(place->second.import);
                    if (m_out.of(store)[i] != Fate::Here) {
                        needed.insert(place->second.import);
                    }
                }
            }
        }
    }
    std::set<std::size_t> alone;
    for (std::size_t i = 0; i < m_backup.imports.size(); ++i) {
        if (named.count(i) == 0) {
            alone.insert(i);
        }
    }
    m_out.imports.resize(m_backup.imports.size());
    take_imports(needed, true);
    take_imports(alone, false);
    m_out.other_half = other_halves(m_backup.imports);
    for (std::size_t i = 0; i < m_out.imports.size(); ++i) {
        if (m_out.imports[i].from == ImportSource::From::Backup) {
            m_out.imports[m_out.other_half[i]].from = ImportSource::From::Backup;
        }
    }
    std::transform(m_out.imports.begin(), m_out.imports.end(), std::back_inserter(m_out.told.files),
                   [](const ImportSource& source) {
                       return source.from == ImportSource::From::Backup ? Fate::Added : Fate::Here;
                   });
    for (std::size_t i = 0; i < m_out.imports.size(); ++i) {
        if (m_backup.imports[i].cut_off && m_out.imports[i].from != ImportSource::From::Nowhere) {
            m_out.told.cut_off_lists.push_back(m_backup.imports[i].name);
        }
    }
}

/* Puts the ids that records have here into the references of a record. */
class Translator {
  public:
    explicit Translator(const Adding& adding) : m_adding(adding) {}

    void
    translate(Store to, const char16_t* key, Fields* fields) {
        const Text uid = text_of(value_in(*fields, key));
        if (!uid.empty()) {
            (*fields)[key] = text_json(id_of(to, uid));
        }
    }

  private:
    Text
    id_of(Store store, const Text& uid) {
        const std::map<Text, Text>& ids = m_adding.ids[static_cast<std::size_t>(store)];
        const auto known = ids.find(uid);
        if (known != ids.end()) {
            return known->second;
        }
        Text& nobody = m_nobody[uid];
        nobody = nobody.empty() ? new_id() : nobody;
        return nobody;
    }

    const Adding& m_adding;
    std::map<Text, Text> m_nobody;
};

} // namespace

Adding
work_out(const Holding& backup, const Holding& here, bool replaces) {
    return Planner(backup, here, replaces).run();
}

Fields
added_settings(const Backup& backup, const Adding& adding) {
    Fields out = backup.settings;
    const auto translate = [&adding](const Text& kind, const char16_t* key, Fields* fields) {
        const Store store = kind == u"scan" ? Store::ScanLists : Store::Systems; /* no other kind has an id */
        const std::map<Text, Text>& ids = adding.ids[static_cast<std::size_t>(store)];
        const auto known = ids.find(text_of(value_in(*fields, key)));
        if (known != ids.end()) {
            (*fields)[key] = text_json(known->second);
        }
    };
    translate(text_of(value_in(out, u"listen/lastStartedKind")), u"listen/lastStartedUid", &out);
    const Text key = u"listen/pinned"; /* a text that holds a list */
    const std::string text = dsd_session::c_text(text_of(value_in(out, key.c_str())));
    std::vector<Json> pins;
    if (parse_list(text.data(), text.size(), &pins) && !pins.empty()) {
        for (Json& pin : pins) {
            Fields members = members_of(pin);
            translate(text_of(value_in(members, u"kind")), u"uid", &members);
            pin = object_json(members);
        }
        const Json all = list_json(pins);
        out[key] = text_json(dsd_session::from_c_text(std::string(all.begin(), all.end())));
    }
    return out;
}

std::vector<Row>
added_rows(const Holding& backup, const Adding& adding, Store store, const std::string& mark,
           const std::function<Text(const ImportPlace& place)>& path_of) {
    std::vector<Row> out;
    Translator ids(adding);
    const std::vector<Row>& rows = backup.of(store);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (adding.of(store)[i] == Fate::Here) {
            continue;
        }
        Row row;
        row.mark = mark;
        row.uid = adding.ids[static_cast<std::size_t>(store)].at(rows[i].uid);
        Fields fields = rows[i].fields;
        fields[u"uid"] = text_json(row.uid);
        for (const NamedFile& file : files_of(store, fields)) {
            const auto place = backup.places.find(file.path);
            fields[file.key] = text_json(place != backup.places.end() ? path_of(place->second) : Text());
        }
        if (store == Store::Profiles) { /* the window makes these for the files here */
            for (const char16_t* const key : {u"compiled", u"runtimeRef", u"pastRuntimeRefs"}) {
                fields.erase(key);
            }
        } else if (store == Store::Systems) {
            ids.translate(Store::Profiles, u"decryptionProfileUid", &fields);
        } else if (fields.count(u"entries") != 0) {
            std::vector<Json> entries = elements_of(fields[u"entries"]);
            for (Json& entry : entries) {
                Fields members = members_of(entry);
                ids.translate(Store::Systems, u"systemUid", &members);
                ids.translate(Store::Profiles, u"decryptionProfileUid", &members);
                entry = object_json(members);
            }
            fields[u"entries"] = list_json(entries);
        }
        settle(store, Fields(), fields, &fields);
        row.fields = std::move(fields);
        out.push_back(std::move(row));
    }
    return out;
}

} // namespace dsd_library
