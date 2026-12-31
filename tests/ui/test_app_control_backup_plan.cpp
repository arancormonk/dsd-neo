// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief The part of APP_CONTROL_BACKUP about what adding a backup comes to (backup_plan.h). */

#include <algorithm>
#include <array>
#include <cstddef>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_backup.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "backup_checks.h"
#include "backup_content.h"
#include "backup_plan.h"
#include "library_files.h"
#include "stored_json.h"
#include "stored_record_checks.h"

namespace backup_checks {

namespace {

using dsd_library::Adding;
using dsd_library::AddPlan;
using dsd_library::Fate;
using dsd_library::ImportPlace;
using dsd_library::ImportSource;
using dsd_library::Status;

/* The path that a record of @p side names the import @p import by. */
Text
path_of(const Side& side, std::size_t import) {
    const auto place = std::find_if(side.holding.places.begin(), side.holding.places.end(), [import](const auto& p) {
        return p.second.import == import && p.second.companion.empty();
    });
    CHECK(place != side.holding.places.end());
    return place->first;
}

/* Puts into @p here what of @p backup is not there. @return What that was. */
Adding
add(const Side& backup, Side* here) {
    static int added = 0;
    const Adding adding = dsd_library::work_out(backup.holding, here->holding);
    std::vector<Text> paths;
    for (std::size_t i = 0; i < adding.imports.size(); ++i) {
        const ImportSource& source = adding.imports[i];
        paths.emplace_back();
        if (source.from == ImportSource::From::Here) {
            paths.back() = path_of(*here, source.ours);
        } else if (source.from == ImportSource::From::Backup) {
            paths.back() = wide("/new" + std::to_string(added++));
            here->holding.places[paths.back()] = {here->holding.imports.size(), std::string()};
            here->holding.imports.push_back(backup.holding.imports[i]);
        }
    }
    for (const Store store : {Store::Profiles, Store::Systems, Store::ScanLists}) {
        const std::vector<Row> rows =
            dsd_library::added_rows(backup.holding, adding, store, "m", [&](const ImportPlace& place) {
                here->holding.imports[here->holding.places.at(paths[place.import]).import].named = true;
                return paths[place.import];
            });
        std::copy(rows.begin(), rows.end(), std::back_inserter(here->holding.of(store)));
        CHECK(rows.size() == AddPlan::added(adding.of(store)));
    }
    return adding;
}

/* One of everything: a system with a list, a profile with a key file, and a scan list with both. */
Side
one_of_each(const std::string& frequency, const std::string& groups, const std::string& keys) {
    Side out;
    out.import("/g", "group", "g.csv", groups);
    out.import("/k", "keysDec", "k.csv", keys);
    out.import("/alone", "src", "alone.csv", "nobody names it");
    out.add(Store::Profiles, "{'uid':'p','label':'p','legacyCsvPath':'/k','compiled':{},'runtimeRef':'r'}");
    out.add(Store::Systems,
            "{'uid':'#5','name':'s','freqMhz':'" + frequency + "','groupCsvPath':'/g','decryptionProfileUid':'p'}");
    out.add(Store::ScanLists, "{'uid':'l','name':'l','groupCsvPath':'/g','entries':[{'uid':'e','kind':'system',"
                              "'systemUid':'#5'},{'uid':'f','decryptionProfileUid':'p'}]}");
    return out;
}

Text
value(const Row& row, const char16_t* key) {
    return dsd_library::text_of(dsd_library::value_in(row.fields, key));
}

Text
system_id(const std::string& end) {
    return wide(quoted("#" + end));
}

std::vector<Fate>
fates(std::size_t count, Fate fate) {
    return std::vector<Fate>(count, fate);
}

/* The same backup twice, and backups that differ from it in one thing. */
void
twice() {
    Side here;
    const Side backup = one_of_each("450.1", "a", "1,2");
    const Adding first = add(backup, &here);
    CHECK(first.told.systems == fates(1, Fate::Added) && first.told.scan_lists == fates(1, Fate::Added));
    CHECK(first.told.profiles == fates(1, Fate::Added) && first.told.files == fates(3, Fate::Added));
    const Row system = here.holding.of(Store::Systems)[0];
    CHECK(system.uid == system_id("5") && system.mark == "m" && value(system, u"decryptionProfileUid") == u"p");
    /* The system and the list share one file still. */
    CHECK(value(system, u"groupCsvPath") == value(here.holding.of(Store::ScanLists)[0], u"groupCsvPath"));
    const dsd_library::Fields profile = here.holding.of(Store::Profiles)[0].fields;
    CHECK(profile.count(u"compiled") == 0 && profile.count(u"runtimeRef") == 0);
    CHECK(add(backup, &here).told.is_empty() && here.holding.imports.size() == 3);

    /* Another frequency: the system and the list that has it, with the profile that is here and a file of their own. */
    const Adding other = add(one_of_each("450.2", "a", "1,2"), &here);
    CHECK(other.told.profiles == fates(1, Fate::Here) && other.told.systems == fates(1, Fate::AddedVersion));
    CHECK(other.told.scan_lists == fates(1, Fate::AddedVersion) && AddPlan::added(other.told.files) == 1);
    const Row second = here.holding.of(Store::Systems)[1];
    CHECK(second.uid != system_id("5") && !second.uid.empty() && value(second, u"decryptionProfileUid") == u"p");
    CHECK(value(second, u"groupCsvPath") != value(system, u"groupCsvPath"));
    const auto entries = dsd_library::elements_of(here.holding.of(Store::ScanLists)[1].fields.at(u"entries"));
    CHECK(dsd_library::text_of(dsd_library::value_in(dsd_library::members_of(entries[0]), u"systemUid")) == second.uid);
    /* A key in a file: all three. A row of the talkgroup list: not the profile. */
    const Adding key = add(one_of_each("450.1", "a", "1,3"), &here);
    CHECK(AddPlan::versions(key.told.profiles) == 1 && AddPlan::versions(key.told.systems) == 1);
    CHECK(value(here.holding.of(Store::Systems)[2], u"decryptionProfileUid")
          == here.holding.of(Store::Profiles)[1].uid);
    const Adding groups = add(one_of_each("450.1", "b", "1,2"), &here);
    CHECK(AddPlan::here(groups.told.profiles) == 1 && AddPlan::versions(groups.told.systems) == 1);
    /* All four again. */
    for (const Side& again : {one_of_each("450.1", "a", "1,2"), one_of_each("450.2", "a", "1,2"),
                              one_of_each("450.1", "a", "1,3"), one_of_each("450.1", "b", "1,2")}) {
        CHECK(add(again, &here).told.is_empty());
    }
}

/* One here answers for one of the backup. */
void
twins() {
    Side backup;
    backup.import("/a", "group", "g.csv", "x");
    backup.import("/b", "group", "g.csv", "x");
    backup.import("/c", "group", "g.csv", "x");
    backup.add(Store::Systems, "{'uid':'#1','name':'n','groupCsvPath':'/a'}");
    backup.add(Store::Systems, "{'uid':'#2','name':'n','groupCsvPath':'/b'}");
    Side here;
    here.import("/x", "group", "g.csv", "x").named = true;
    here.add(Store::Systems, "{'uid':'#2','name':'n','groupCsvPath':'/x'}");
    const Adding adding = add(backup, &here);
    /* The one with its id; the other one is no other version. */
    CHECK(adding.told.systems == (std::vector<Fate>{Fate::Added, Fate::Here}));
    CHECK(adding.ids[0].at(system_id("1")) == system_id("1") && adding.ids[0].at(system_id("2")) == system_id("2"));
    /* Its file comes with it, and the one that nobody names is the one here. */
    CHECK(adding.told.files == (std::vector<Fate>{Fate::Added, Fate::Here, Fate::Here}));
    CHECK(add(backup, &here).told.is_empty() && here.holding.of(Store::Systems).size() == 2);
}

/* What an adding that was stopped has left is used: a file nobody names, but none that somebody does. */
void
after_a_stop() {
    const Side backup = one_of_each("450.1", "a", "1,2");
    Side here;
    here.import("/taken", "group", "g.csv", "a").named = true;
    here.import("/left", "group", "g.csv", "a");
    here.import("/keys", "keysDec", "k.csv", "1,2").named = true;
    here.add(Store::Profiles, "{'uid':'p','label':'p','legacyCsvPath':'/keys'}");
    const Adding adding = add(backup, &here);
    CHECK(adding.told.profiles == fates(1, Fate::Here) && adding.told.systems == fates(1, Fate::Added));
    CHECK(adding.told.files == (std::vector<Fate>{Fate::Here, Fate::Here, Fate::Added}));
    CHECK(value(here.holding.of(Store::Systems)[0], u"groupCsvPath") == u"/left");
    CHECK(adding.relied_on.count(1) == 1 && adding.relied_on.count(2) == 1);
}

void
ids() {
    Side backup;
    backup.add(Store::Profiles, "{'uid':'#A','label':'a'}");
    backup.add(Store::Profiles, "{'uid':'taken','label':'b'}");
    backup.add(Store::Profiles, "{'uid':'free','label':'c'}");
    backup.add(Store::Systems, "{'uid':'#1','name':'1','decryptionProfileUid':'#A'}");
    backup.add(Store::Systems, "{'uid':'#2','name':'2','decryptionProfileUid':'taken'}");
    backup.add(Store::Systems, "{'uid':'#3','name':'3','decryptionProfileUid':'gone'}");
    backup.add(Store::ScanLists,
               "{'uid':'l','entries':[{'uid':'e','kind':'system','systemUid':'#9'},{'decryptionProfileUid':''}]}");
    Side here;
    /* A system with keys of its own gets a profile with its id at the next start of the window. */
    here.add(Store::Systems, "{'uid':'#a','name':'x','encKeyType':'basic','encKeyValue':'5'}");
    here.add(Store::Systems, "{'uid':'#9','name':'y'}");
    here.add(Store::Profiles, "{'uid':'TAKEN','label':'z'}");
    here.add(Store::Profiles, "{'uid':'gone','label':'z'}");
    const Adding adding = add(backup, &here);
    const auto& profiles = adding.ids[2];
    CHECK(profiles.at(system_id("A")) != system_id("A") && profiles.at(u"taken") != u"taken"
          && profiles.at(u"free") == u"free");
    const std::vector<Row>& systems = here.holding.of(Store::Systems);
    CHECK(value(systems[2], u"decryptionProfileUid") == profiles.at(system_id("A")));
    CHECK(value(systems[3], u"decryptionProfileUid") == profiles.at(u"taken"));
    /* A reference to nothing leads nowhere here too, whatever has that id. */
    const Text lost = value(systems[4], u"decryptionProfileUid");
    CHECK(!lost.empty() && lost != u"gone");
    const auto entries = dsd_library::elements_of(here.holding.of(Store::ScanLists)[0].fields.at(u"entries"));
    const auto first = dsd_library::members_of(entries[0]);
    CHECK(dsd_library::text_of(dsd_library::value_in(first, u"systemUid")) != system_id("9"));
    CHECK(dsd_library::text_of(dsd_library::value_in(dsd_library::members_of(entries[1]), u"decryptionProfileUid"))
              .empty());
    CHECK(add(backup, &here).told.is_empty());
    /* Two profiles here with one id: the second one can be named by nobody, so it is none to go to. */
    Side doubled;
    doubled.add(Store::Profiles, "{'uid':'q','label':'q'}");
    doubled.add(Store::Profiles, "{'uid':'q','label':'free'}");
    doubled.add(Store::Profiles, "{'label':'free'}");
    Side one;
    one.add(Store::Profiles, "{'uid':'free','label':'free'}");
    CHECK(add(one, &doubled).told.profiles == fates(1, Fate::Added));
}

/* An id that a record here names although nothing has it is not given to a record of the backup. */
void
ids_named_here() {
    const auto side = [](const std::string& more) {
        Side out;
        out.add(Store::ScanLists, "{'uid':'l','name':'l','entries':[{'uid':'e','kind':'system','systemUid':'#" + more
                                      + "'},{'uid':'f','decryptionProfileUid':'p" + more + "'}]}");
        out.add(Store::Systems, "{'uid':'#7','name':'x','decryptionProfileUid':'q" + more + "'}");
        return out;
    };
    Side here = side("1");
    Side backup = side("2");
    backup.add(Store::Systems, "{'uid':'#1','name':'y'}");
    for (const char* const profile : {"p1", "q1"}) {
        backup.add(Store::Profiles, "{'uid':'" + std::string(profile) + "','label':'" + profile + "'}");
    }
    const Adding adding = add(backup, &here);
    CHECK(adding.told.scan_lists == fates(1, Fate::Here) && adding.told.systems[0] == Fate::Here);
    CHECK(adding.ids[0].at(system_id("1")) != system_id("1"));
    CHECK(adding.ids[2].at(u"p1") != u"p1" && adding.ids[2].at(u"q1") != u"q1");
    CHECK(add(backup, &here).told.is_empty());

    /* Nor is that of a profile which is missing here given to a system: its own keys become a profile with that id. */
    Side names_profile;
    names_profile.add(Store::Systems, "{'uid':'#1','name':'x','decryptionProfileUid':'#8'}");
    names_profile.add(Store::Systems, "{'uid':'#2','name':'y','decryptionProfileUid':'#9'}");
    names_profile.add(Store::Profiles, "{'uid':'#9','label':'there'}");
    Side keys;
    keys.add(Store::Systems, "{'uid':'#8','name':'a','encKeyType':'basic','encKeyValue':'5'}");
    keys.add(Store::Systems, "{'uid':'#9','name':'b'}");
    const Adding systems = add(keys, &names_profile);
    CHECK(systems.ids[0].at(system_id("8")) != system_id("8") && systems.ids[0].at(system_id("9")) == system_id("9"));
}

/* A list as it was goes before one that has grown: here they come in another order than in the backup. */
void
equal_first() {
    const std::string list = "id,mode,name\n100,A,Dispatch\n";
    const std::string grown = list + "300,D,Unit,,scope=dmr:1A:2\n";
    Side backup;
    Side here;
    backup.import("/a", "group", "g.csv", list);
    backup.import("/b", "group", "g.csv", grown);
    here.import("/x", "group", "g.csv", grown);
    here.import("/y", "group", "g.csv", list);
    CHECK(add(backup, &here).told.is_empty());
    Side one;
    one.import("/x", "group", "g.csv", grown);
    const Adding adding = add(backup, &one);
    CHECK(adding.told.files == (std::vector<Fate>{Fate::Added, Fate::Here}));
}

/* The two halves of a RadioReference system come in together, or neither does. */
void
pairs() {
    const auto pair = [](const std::string& map) {
        Side out;
        for (const char* const half : {"group", "chan"}) {
            const std::string name = std::string("Town ") + half + ".csv";
            ImportCopy& copy = out.import("/" + name, half, name, "");
            copy.record.rr.sid = 7;
            copy.file = new_file(copy.record.rr.kind[0] == 'c' ? map : "list", name);
        }
        out.import("/other", "src", "other.csv", "other");
        return out;
    };
    /* As they lie in one folder. */
    const auto together = [](Side side) {
        const std::string folder = side.holding.imports[0].file.substr(0, side.holding.imports[0].file.rfind('/'));
        const std::string map = folder + "/Town chan.csv";
        CHECK(dsd_move_over(side.holding.imports[1].file.c_str(), map.c_str()) == 0);
        side.holding.imports[1].file = map;
        return side;
    };
    Side here = together(pair("map"));
    CHECK(add(together(pair("map")), &here).told.is_empty());
    const Side backup = together(pair("another map"));
    const Adding adding = add(backup, &here);
    CHECK(adding.told.files == (std::vector<Fate>{Fate::Added, Fate::Added, Fate::Here}));
    CHECK(adding.other_half == (std::vector<std::size_t>{1, 0, 2}));
    CHECK(add(backup, &here).told.is_empty());
}

/* Many that are called the same are not each compared with all others (the test's time limit). */
void
many() {
    Side backup;
    for (int i = 1000; i < 4000; ++i) {
        const std::string number = std::to_string(i);
        std::string json = "{'uid':'00000000-0000-4000-8000-00000000";
        json.append(number).append("','name':'n','freqMhz':'").append(number).append("'}");
        backup.add(Store::Systems, json);
    }
    CHECK(dsd_library::work_out(backup.holding, backup.holding).told.is_empty());
}

/* ---- A staged backup ---- */

/* @p index and @p files, by their paths in `imports`, read as a backup. */
std::shared_ptr<const dsd_library::Backup>
read(const std::string& index, const std::vector<std::pair<std::string, std::string>>& files) {
    const std::string first = new_file(quoted(index), "stores/imported_files.json");
    const std::string folder = first.substr(0, first.rfind("/stores/"));
    for (const auto& file : files) {
        const std::string path = folder + "/files/imports/" + file.first;
        CHECK(dsd_library::make_folders(path.substr(0, path.rfind('/'))) == 0);
        CHECK(dsd_move_over(new_file(file.second).c_str(), path.c_str()) == 0);
    }
    const auto out = dsd_library::read_backup(folder, "/r");
    CHECK(out != nullptr);
    return out;
}

/* A list that names a file of its own bundle by a way down, or one by its whole path, finds it wherever it is. One that
   names another import by its place may not, nor one whose way leads up, and the user is told of it; not of one that is
   damaged or names nothing in the backup. */
void
names() {
    const std::string index = "[{'path':'/r/imports/bundles/a/t.csv','name':'t.csv','type':'trunkTargets','bundleRoot':"
                              "'/r/imports/bundles/a'},{'path':'/r/imports/bundles/b/k.csv','name':'k.csv','type':"
                              "'keysHex','bundleRoot':'/r/imports/bundles/b'}]";
    const auto is_cut_off = [&index](const std::string& targets_name, const std::string& map_names) {
        const auto backup = read(
            index,
            {{"bundles/a/t.csv", "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\na,p25-trunk,851012500,"
                                     + targets_name + ",,,\n"},
             {"bundles/a/r/0.csv", "channel,frequency,mode,keys_hex_csv\n1,851012500,p25," + map_names + "\n"},
             {"bundles/a/r/1.csv", "keys"},
             {"bundles/b/k.csv", "keys"}});
        const Side here;
        const Adding adding = dsd_library::work_out(backup->holding, here.holding);
        CHECK(adding.told.status == Status::Ok && AddPlan::added(adding.told.files) == 2);
        CHECK(adding.told.cut_off_lists.empty() || adding.told.cut_off_lists == std::vector<std::string>({"t.csv"}));
        return !adding.told.cut_off_lists.empty();
    };
    CHECK(is_cut_off("r/0.csv", "../../b/k.csv") && is_cut_off("../b/k.csv", "1.csv"));
    CHECK(is_cut_off("../a/r/0.csv", "1.csv") && is_cut_off("r/0.csv", "../../a/r/1.csv"));
    for (const auto& names : {std::make_pair("r/0.csv", "1.csv"), std::make_pair("./r/0.csv", "1.csv"),
                              std::make_pair("r/0.csv", "/somewhere/keys.csv"), std::make_pair("r/0.csv", "gone.csv"),
                              std::make_pair("gone.csv", "1.csv"), std::make_pair("r/0.csv\nno list", "1.csv")}) {
        CHECK(!is_cut_off(names.first, names.second));
    }
}

/* What the phone would not refresh is the user's own. */
void
provenance() {
    const auto sid = [](const std::string& more, const std::string& map = "channel,frequency\n1,450000000\n") {
        const auto backup =
            read("[{'path':'/r/imports/m.csv','name':'m.csv','type':'chan','rrSid':7," + more + "}]", {{"m.csv", map}});
        const dsd_library::ImportCopy& copy = backup->holding.imports.at(0);
        CHECK(copy.record.rr.sid != 0 || copy.record.rr.site_ids[0] == '\0');
        return copy.record.rr.sid;
    };
    CHECK(sid("'rrKind':'chan','rrSiteIds':'12,34'") == 7);
    CHECK(sid("'rrKind':'chan','rrSiteIds':'12\\u0000,34'") == 0);
    /* What is damaged, or names a file, is none of its files as they came. */
    CHECK(sid("'rrKind':'chan','rrSiteIds':'12'", std::string(5, '\0')) == 0);
    CHECK(sid("'rrKind':'chan','rrSiteIds':'12'", "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,k.csv\n") == 0);
    for (const char* const sites : {"12 ", "12,0", "12,12", ""}) {
        CHECK(sid("'rrKind':'chan','rrSiteIds':'" + std::string(sites) + "'") == 0);
    }
    CHECK(sid("'rrKind':'group','rrSiteIds':'12'") == 0 && sid("'rrSiteIds':'12'") == 0);
}

/* A file of a bundle that a record names comes with its import. */
void
bundles() {
    Side backup;
    backup.import("/m", "chan", "m.csv", "map");
    backup.companion("/m/k", "r/1.csv", "keys");
    backup.add(Store::Systems, "{'uid':'#1','keyCsvPath':'/m/k'}");
    const Side here;
    const Adding adding = dsd_library::work_out(backup.holding, here.holding);
    CHECK(adding.imports[0].from == ImportSource::From::Backup);
    const std::vector<Row> rows =
        dsd_library::added_rows(backup.holding, adding, Store::Systems, "m", [](const ImportPlace& place) {
            CHECK(place.import == 0 && place.companion == "r/1.csv");
            return Text(u"/there");
        });
    CHECK(value(rows[0], u"keyCsvPath") == u"/there");
}

} // namespace

int
plans() {
    twice();
    twins();
    after_a_stop();
    ids();
    ids_named_here();
    equal_first();
    pairs();
    many();
    bundles();
    names();
    provenance();
    return 0;
}

} // namespace backup_checks
