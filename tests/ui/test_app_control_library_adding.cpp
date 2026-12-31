// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_LIBRARY_ADDING_*: a staged backup added to the library with its files, again, beside another
 * program that changes something at each step, and stopped or failing at each step. */

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_backup.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_references.h"
#include "stored_json.h"
#include "stored_record_checks.h"
#include "text_rules.h"

namespace dsd_library {
struct Backup;
}

namespace library_checks {

namespace {

using dsd_library::AddedAll;
using dsd_library::AddPlan;
using dsd_library::Backup;
using dsd_library::Fate;

constexpr const char* kRoot = "/r";
constexpr const char* kMap = "channel,frequency\n1,450000000\n";
constexpr const char* kTargets = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes";
constexpr const char* kGroups = "id,mode,name\n100,A,Dispatch\n";
constexpr const char* kLearned = "300,D,Unit,,scope=dmr:1A:2\n";

/* The files of a backup by their paths, and its stores by their names, with single quotes for double ones. */
using Parts = std::map<std::string, std::string>;

/* Everything a backup can have: a pair from RadioReference with a recipe on one half, a target list in its bundle, a
   channel map beside its bundle, a profile with a key file, a file that nobody names, and both kinds of scan lists. */
Parts
whole_backup() {
    const std::string site = "'rrSid':7,'rrSiteIds':'1','rrPartialEnc':false,'rrEncryptionPolicy':2";
    Parts out;
    out["files/imports/County group.csv"] = kGroups;
    out["files/imports/County chan.csv"] = kMap;
    out["files/imports/own_1.csv"] = "own";
    out["files/imports/keys.csv"] = "1,2\n";
    out["files/imports/bundles/b1/targets.csv"] = std::string(kTargets) + "\na,p25-trunk,851012500,r1/0.csv,,,\n";
    out["files/imports/bundles/b1/r1/0.csv"] = kMap;
    out["files/imports/map.csv"] = kMap;
    out["files/imports/bundles/b2/r2/0.csv"] = "keys";
    out["stores/imported_files.json"] =
        "[{'path':'/r/imports/County group.csv','name':'County group.csv','type':'group','rrKind':'group'," + site
        + ",'rrRecipe':{'protocol':'p25','tuneHz':851012500,'trunking':true,'systemName':'County'}},"
          "{'path':'/r/imports/County chan.csv','name':'County chan.csv','type':'chan','rrKind':'chan',"
        + site
        + "},{'path':'/r/imports/own_1.csv','name':'own.csv','type':'group','accepted':1,'skipped':0},"
          "{'path':'/r/imports/keys.csv','name':'keys.csv','type':'keysDec'},"
          "{'path':'/r/imports/bundles/b1/targets.csv','name':'My targets.csv','type':'trunkTargets',"
          "'bundleRoot':'/r/imports/bundles/b1'},"
          "{'path':'/r/imports/map.csv','name':'map.csv','type':'chan','bundleRoot':'/r/imports/bundles/b2'}]";
    out["stores/decryption_profiles.json"] =
        "[{'uid':'p','label':'p','protocol':'p25','keySource':'csv','legacyCsvPath':'/r/imports/keys.csv'}]";
    out["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','groupCsvPath':'/r/imports/County group.csv',"
        "'chanCsvPath':'/r/imports/County chan.csv','freqMhz':'851.0125','filePath':''},"
        "{'uid':'0a0b0c0d-0000-4000-8000-000000000002','name':'two','chanCsvPath':'/r/imports/map.csv',"
        "'decryptionProfileUid':'p'}]";
    out["stores/scan_lists.json"] =
        "[{'uid':'l','name':'l','targetSource':'csv','targetsCsvPath':'/r/imports/bundles/b1/targets.csv'},"
        "{'uid':'m','name':'m','entries':[{'uid':'e','kind':'system','systemUid':"
        "'0a0b0c0d-0000-4000-8000-000000000001','decryptionProfileUid':'p'}]}]";
    return out;
}

constexpr int kImports = 6;

/* One of each store with a file of its own, for what is done at every step. */
Parts
small_backup() {
    const Parts whole = whole_backup();
    Parts out;
    for (const char* const part :
         {"files/imports/County group.csv", "files/imports/keys.csv", "files/imports/bundles/b1/targets.csv",
          "files/imports/bundles/b1/r1/0.csv", "stores/decryption_profiles.json"}) {
        out[part] = whole.at(part);
    }
    out["stores/imported_files.json"] =
        "[{'path':'/r/imports/County group.csv','name':'County "
        "group.csv','type':'group','rrKind':'group','rrSid':7,'rrSiteIds':'1'},"
        "{'path':'/r/imports/keys.csv','name':'keys.csv','type':'keysDec'},"
        "{'path':'/r/imports/bundles/b1/targets.csv','name':'My targets.csv','type':'trunkTargets',"
        "'bundleRoot':'/r/imports/bundles/b1'}]";
    out["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','groupCsvPath':'/r/imports/County group.csv',"
        "'decryptionProfileUid':'p'}]";
    out["stores/scan_lists.json"] =
        "[{'uid':'l','name':'l','targetSource':'csv','targetsCsvPath':'/r/imports/bundles/b1/targets.csv'}]";
    return out;
}

/* A system with its talkgroup list alone. */
Parts
one_system() {
    Parts out;
    out["files/imports/County group.csv"] = kGroups;
    out["stores/imported_files.json"] = "[{'path':'/r/imports/County group.csv','name':'County "
                                        "group.csv','type':'group','rrKind':'group','rrSid':7,'rrSiteIds':'1'}]";
    out["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','groupCsvPath':'/r/imports/County group.csv'}]";
    return out;
}

std::string
staged_folder(const std::string& name = "staged") {
    return in_temporary(name);
}

/* Stages @p parts in the folder @p name, as stage_restore() leaves a backup. What was there goes: a backup that was read
   from it has no files any more. */
std::shared_ptr<const Backup>
stage(const Parts& parts, const std::string& name = "staged") {
    const std::string folder = staged_folder(name);
    (void)dsd_remove_tree(folder.c_str());
    for (const auto& part : parts) {
        const std::string path = folder + "/" + part.first;
        CHECK(dsd_library::make_folders(path.substr(0, path.rfind('/'))) == 0);
        std::string text = part.second;
        if (part.first.compare(0, 7, "stores/") == 0) {
            std::replace(text.begin(), text.end(), '\'', '"');
        }
        put_text(path, text);
    }
    return dsd_library::read_backup(folder, kRoot);
}

/* Replaces the one @p from in @p text. */
void
change(std::string* text, const std::string& from, const std::string& to) {
    const std::size_t at = text->find(from);
    CHECK(at != std::string::npos);
    text->replace(at, from.size(), to);
}

std::string
imported(const std::string& name) {
    std::string out = name;
    std::replace(out.begin(), out.end(), '/', kSeparator);
    return import_file(out);
}

/* How many imports there are, whose files are there; each can be read. */
int
count_imports() {
    dsd_app_import_list all;
    CHECK(dsd_app_import_list_read(&all) == DSD_APP_IMPORTS_READ);
    for (std::size_t i = 0; i < all.count; ++i) {
        CHECK(all.entries[i].state == DSD_APP_IMPORT_VALID);
    }
    const int out = static_cast<int>(all.count);
    dsd_app_import_list_free(&all);
    return out;
}

/* The path of the import that is called @p name, with '/' on every system, as records have it. */
std::string
called(const std::string& name) {
    std::string out;
    dsd_app_import_list all;
    CHECK(dsd_app_import_list_read(&all) == DSD_APP_IMPORTS_READ);
    for (std::size_t i = 0; i < all.count; ++i) {
        out = name == dsd_app_import_shown_name(&all.entries[i]) ? all.entries[i].path : out;
    }
    dsd_app_import_list_free(&all);
#ifdef _WIN32
    std::replace(out.begin(), out.end(), '\\', '/');
#endif
    return out;
}

/* The path that the record @p uid has in @p key. */
std::string
path_in(const Library& library, Store store, const std::string& uid, const char16_t* key) {
    const Row* const row = library.find(store, wide(uid));
    CHECK(row != nullptr);
    return dsd_session::c_text(dsd_library::text_of(dsd_library::value_in(row->fields, key)));
}

/* Each file that a record names is there with its record, and what a list names is there too. */
void
check_nothing_dangles(Library* library) {
    CHECK(library->load() == Status::Ok);
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        for (const Row& row : library->rows(store)) {
            for (const dsd_library::NamedFile& file : dsd_library::files_of(store, row.fields)) {
                const std::string path = dsd_session::c_text(file.path);
                CHECK(is_there(path) && is_there(path + ".rr"));
            }
            const Text profile = dsd_library::text_of(dsd_library::value_in(row.fields, u"decryptionProfileUid"));
            CHECK(profile.empty() || library->find(Store::Profiles, profile) != nullptr);
        }
    }
    const Row* const list = library->find(Store::ScanLists, wide("m"));
    CHECK(list == nullptr || library->find(Store::Systems, wide(kSystem)) != nullptr);
}

/* How many changes have left a folder. */
int
left_staged() {
    int count = 0;
    const auto one = [](const char* /*name*/, void* user) {
        ++*static_cast<int*>(user);
        return 0;
    };
    CHECK(!is_there(imported(".staging")) || dsd_dir_list_all(imported(".staging").c_str(), one, &count) == 0);
    return count;
}

/* Everything of @p backup is here, each once, and nothing else. */
void
check_all_there(Library* library, const Backup& backup) {
    check_nothing_dangles(library);
    const AddPlan again = library->plan_add(backup);
    CHECK(again.status == Status::Ok && again.is_empty() && left_staged() == 0);
    CHECK(library->rows(Store::Systems).size() == again.systems.size());
    CHECK(library->rows(Store::ScanLists).size() == again.scan_lists.size());
    CHECK(library->rows(Store::Profiles).size() == again.profiles.size());
    CHECK(static_cast<std::size_t>(count_imports()) == again.files.size());
}

/* Each file that is here has all of what small_backup() has for it: @return how many there are. */
int
count_whole_files() {
    const Parts parts = small_backup();
    dsd_app_import_list all;
    CHECK(dsd_app_import_list_read(&all) == DSD_APP_IMPORTS_READ && all.gone == 0);
    for (std::size_t i = 0; i < all.count; ++i) {
        const std::string path = all.entries[i].path;
        const std::string name = dsd_app_import_shown_name(&all.entries[i]);
        const bool bundle = name == "My targets.csv";
        CHECK(all.entries[i].state == DSD_APP_IMPORT_VALID);
        CHECK(text_at(path) == parts.at("files/imports/" + (bundle ? "bundles/b1/targets.csv" : name)));
        CHECK(!bundle || text_at(path.substr(0, path.find_last_of("/\\")) + "/r1/0.csv") == kMap);
    }
    const int out = static_cast<int>(all.count);
    dsd_app_import_list_free(&all);
    return out;
}

/* Takes away all that was added. */
void
empty_library() {
    put_stores("", "", "");
    (void)dsd_remove_tree(import_file("").substr(0, import_file("").size() - 1).c_str());
    CHECK(dsd_mkdir(at("imports").c_str(), 0700) == 0);
}

AddedAll
add_now(Library* library, const Backup& backup) {
    const AddPlan plan = library->plan_add(backup);
    CHECK(plan.status == Status::Ok);
    return library->add_all(backup, plan);
}

/* The next program after one that was stopped: it finds nothing half way and adds the rest. Then it begins anew, and is
   stopped before the step with the number @p word of those that change something. */
int
add_until(const std::string& word) {
    const int last = std::stoi(word);
    const std::shared_ptr<const Backup> backup = dsd_library::read_backup(staged_folder(), kRoot);
    CHECK(backup != nullptr);
    share();
    Library library(kPatientMs);
    if (last > 0) {
        check_nothing_dangles(&library);
        CHECK(add_now(&library, *backup).status == Status::Ok);
        check_all_there(&library, *backup);
        empty_library();
    }
    const AddPlan plan = library.plan_add(*backup);
    int number = 0;
    const AllSteps steps([last, &number](int /*number*/, bool changes) {
        if (changes && number++ == last) {
            std::_Exit(kStopped);
        }
        return StepFate::Go;
    });
    CHECK(library.add_all(*backup, plan).status == Status::Ok);
    return 0;
}

} // namespace

/* ---- What comes in ---- */

int
adding_twice() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::shared_ptr<const Backup> backup = stage(whole_backup());
    CHECK(backup != nullptr);
    /* A name that is taken, and one that a system has for a file that is gone. */
    put_text(imported("County chan.csv"), "the user's own");
    put_stores(
        object(naming(u"keyCsvPath", imported("own.csv"))).insert(1, "\"uid\":\"" + std::string(kSecond) + "\","), "",
        "");
    const AddPlan plan = library.plan_add(*backup);
    CHECK(plan.status == Status::Ok && plan.mark == kMark && plan.systems.size() == 2);
    CHECK(AddPlan::added(plan.systems) == 2 && AddPlan::versions(plan.systems) == 1); /* its id is taken */
    CHECK(AddPlan::added(plan.scan_lists) == 2 && AddPlan::added(plan.profiles) == 1);
    CHECK(AddPlan::added(plan.files) == kImports && count_imports() == 0);
    const AddedAll added = library.add_all(*backup, plan);
    CHECK(added.status == Status::Ok && added.systems == 2 && added.scan_lists == 2 && added.profiles == 1);
    CHECK(added.plan.systems == plan.systems && added.left.count == 0 && count_imports() == kImports);
    CHECK(left_staged() == 0);
    CHECK(library.rows(Store::Systems).size() == 3 && text_at(imported("County chan.csv")) == "the user's own");

    /* The pair has one number, and the recipe and the site are in its records. */
    const std::string group = path_in(library, Store::Systems, kSystem, u"groupCsvPath");
    CHECK(group.substr(group.rfind('/') + 1) == "County (2) group.csv" && text_at(group) == kGroups);
    CHECK(text_at(imported("County (2) group.csv")) == kGroups && text_at(imported("County (2) chan.csv")) == kMap);
    dsd_app_import_entry entry;
    CHECK(dsd_app_import_read(imported("County (2) group.csv").c_str(), &entry) == DSD_APP_IMPORT_VALID);
    CHECK(entry.record.rr.recipe.present && entry.record.rr.recipe.tune_hz == 851012500 && entry.record.policy == 2);
    CHECK(std::string(dsd_app_import_shown_name(&entry)) == "County group.csv" && entry.record.rr.sid == 7);
    CHECK(std::string(entry.record.rr.system_name) == "County" && std::string(entry.record.rr.site_ids) == "1");
    CHECK(dsd_app_import_read(called("own.csv").c_str(), &entry) == DSD_APP_IMPORT_VALID);
    CHECK(std::string(entry.path).find("own_1.csv") != std::string::npos && !is_there(imported("own.csv")));
    CHECK(entry.record.counted && entry.record.usable == 1 && entry.record.policy == 3);

    /* The bundles have ids of their own, and what is in them is found from the import as before. */
    const std::string targets = path_in(library, Store::ScanLists, "l", u"targetsCsvPath");
    const std::string folder = targets.substr(0, targets.rfind('/'));
    CHECK(targets.find("/bundles/") != std::string::npos && targets.find("/b1/") == std::string::npos);
    CHECK(text_at(folder + "/r1/0.csv") == kMap);
    CHECK(dsd_app_import_read(targets.c_str(), &entry) == DSD_APP_IMPORT_VALID);
    CHECK(std::string(dsd_app_import_shown_name(&entry)) == "My targets.csv");
    const Row& two = library.rows(Store::Systems)[2];
    const std::string map =
        dsd_session::c_text(dsd_library::text_of(dsd_library::value_in(two.fields, u"chanCsvPath")));
    CHECK(text_at(map.substr(0, map.rfind('/')) + "/bundles/b2/r2/0.csv") == "keys");
    CHECK(narrow(two.uid) != kSecond && two.fields.count(u"decryptionProfileUid") == 1);

    const Row dangling = *library.find(Store::Systems, wide(kSecond));
    CHECK(library.remove(Store::Systems, dangling).status == Status::Ok);
    /* The same one again is nothing, also for a program that has just started. */
    CHECK(library.plan_add(*backup).is_empty());
    Library other(kPatientMs);
    const AddedAll nothing = add_now(&other, *backup);
    CHECK(nothing.status == Status::Ok && nothing.systems == 0 && count_imports() == kImports);
    CHECK(!other.changed(true) && !library.changed(true));

    /* Others that differ in one thing: each brings what differs, and what names it. */
    const auto differs = [&](const char* part, const char* from, const char* to, const char* expected) {
        Parts parts = whole_backup();
        change(&parts[part], from, to);
        const std::shared_ptr<const Backup> next = stage(parts, "staged-2");
        const AddPlan now = library.plan_add(*next);
        std::string said;
        for (const std::vector<Fate>* const fates : {&now.profiles, &now.systems, &now.scan_lists, &now.files}) {
            said += std::to_string(AddPlan::added(*fates));
        }
        if (said != expected) {
            DSD_FPRINTF(stderr, "%s, %s: %s, not %s\n", part, to, said.c_str(), expected);
        }
        CHECK(said == expected && library.add_all(*next, now).status == Status::Ok);
        CHECK(library.plan_add(*next).is_empty() && library.plan_add(*backup).is_empty());
        check_nothing_dangles(&library);
    };
    differs("files/imports/keys.csv", "1,2", "1,3", "1112");                        /* a key, with its map */
    differs("files/imports/County group.csv", "Dispatch", "Fire", "0112");          /* a talkgroup */
    differs("files/imports/bundles/b1/r1/0.csv", "450000000", "460000000", "0011"); /* a file of a bundle */
    differs("stores/imported_files.json", "851012500", "852012500", "0112");        /* a recipe */
    differs("stores/imported_files.json", "'own.csv'", "'own two.csv'", "0001");
    return 0;
}

/* What counts as here: also what the decoder added to, a file without a record, and what an adding left. */
int
adding_what_is_here() {
    make_library();
    share();
    Library library(kPatientMs);
    std::shared_ptr<const Backup> backup = stage(whole_backup());
    CHECK(add_now(&library, *backup).status == Status::Ok);
    /* The decoder learned a name. */
    const std::string group = imported("County group.csv");
    put_text(group, std::string(kGroups) + kLearned);
    CHECK(library.plan_add(*backup).is_empty());
    put_text(group, std::string(kGroups) + "301,A,Fire\n");
    AddPlan plan = library.plan_add(*backup);
    CHECK(AddPlan::versions(plan.systems) == 1 && AddPlan::versions(plan.scan_lists) == 1
          && plan.files[0] == Fate::Added);
    put_text(group, kGroups);
    /* A record of an import that is not understood is none, and neither is a bundle with something else in it. */
    put_text(group + ".rr", "kind = newer\n");
    CHECK(library.plan_add(*backup).files[0] == Fate::Added);
    empty_library();

    /* A list that somebody put there by hand has no record, and none in the index of a backup. */
    Parts parts;
    parts["files/imports/hand.csv"] = "x";
    parts["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','groupCsvPath':'/r/imports/hand.csv'}]";
    backup = stage(parts);
    put_text(imported("hand.csv"), "x");
    put_stores(object(naming(u"groupCsvPath", imported("hand.csv")))
                   .insert(1, "\"uid\":\"" + std::string(kSystem) + "\",\"name\":\"one\","),
               "", "");
    CHECK(library.plan_add(*backup).is_empty());
    put_text(imported("hand.csv"), "y");
    CHECK(add_now(&library, *backup).systems == 1 && text_at(called("hand.csv")) == "x");
    CHECK(library.plan_add(*backup).is_empty());

    /* Files that no backup carries: it has a system and a profile without the ones that they name outside of `imports`.
       A restore right after it brings nothing. */
    empty_library();
    const std::string outside = in_temporary("mine.csv");
    put_text(outside, "x");
    parts.clear();
    parts["stores/decryption_profiles.json"] =
        "[{'uid':'p','label':'p','protocol':'p25','mode':'automatic','keySource':'csv','legacyCsvPath':''}]";
    parts["stores/saved_systems.json"] = "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one',"
                                         "'groupCsvPath':'','decryptionProfileUid':'p'}]";
    backup = stage(parts);
    const auto put_with = [&](const std::string& groups, const std::string& keys) {
        const auto record = [](const char16_t* key, const std::string& path, const std::string& more) {
            Fields out = naming(key, path);
            for (const auto& field : fields(more)) {
                out[field.first] = field.second;
            }
            return object(out);
        };
        put_stores(record(u"groupCsvPath", groups,
                          "{\"uid\":\"" + std::string(kSystem) + R"(","name":"one","decryptionProfileUid":"p"})"),
                   "",
                   record(u"legacyCsvPath", keys,
                          R"({"uid":"p","label":"p","protocol":"p25","mode":"automatic","keySource":"csv"})"));
    };
    put_with(outside, outside);
    CHECK(library.plan_add(*backup).is_empty());
    CHECK(dsd_remove_file(outside.c_str()) == 0); /* whether it is there or not */
    CHECK(library.plan_add(*backup).is_empty());
    /* One in `imports` would have been carried, also one that cannot be read or is gone by now. */
    put_text(imported("broken.csv"), "x");
    put_text(imported("broken.csv") + ".rr", "kind = newer\n");
    for (const char* const name : {"broken.csv", "gone.csv"}) {
        put_with(imported(name), outside);
        plan = library.plan_add(*backup);
        CHECK(AddPlan::versions(plan.systems) == 1 && AddPlan::here(plan.profiles) == 1);
        put_with(outside, imported(name));
        plan = library.plan_add(*backup);
        CHECK(AddPlan::versions(plan.systems) == 1 && AddPlan::versions(plan.profiles) == 1);
    }
    /* The other way round the backup has a file that is not here. */
    parts["files/imports/hand.csv"] = "x";
    change(&parts["stores/saved_systems.json"], "'groupCsvPath':''", "'groupCsvPath':'/r/imports/hand.csv'");
    backup = stage(parts);
    put_with("", outside);
    CHECK(AddPlan::versions(library.plan_add(*backup).systems) == 1);
    put_with(outside, outside);
    CHECK(AddPlan::versions(library.plan_add(*backup).systems) == 1);
    parts.erase("stores/decryption_profiles.json");
    parts["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','groupCsvPath':'/r/imports/hand.csv'}]";
    backup = stage(parts);

    /* Only a list that is no record's names a file: it is somebody's all the same, and the backup brings its own. */
    empty_library();
    const std::string targets = std::string(kTargets) + ",options\na,p25-trunk,851012500,,,,,-G group.csv\n";
    put_text(imported("t.csv"), targets);
    put_text(imported("t.csv") + ".rr", "kind = targets\nsid = 0\n");
    put_text(imported("group.csv"), "x");
    put_text(imported("group.csv") + ".rr", "kind = group\nsid = 0\npartial_enc_as_de = 1\nname = hand.csv\n");
    CHECK(add_now(&library, *backup).systems == 1);
    CHECK(path_in(library, Store::Systems, kSystem, u"groupCsvPath").find("/group.csv") != std::string::npos);
    empty_library();
    put_text(imported("t.csv"), targets);
    put_text(imported("t.csv") + ".rr", "kind = targets\nsid = 0\n");
    put_text(imported("group.csv"), "x");
    put_text(imported("group.csv") + ".rr", "kind = group\nsid = 0\npartial_enc_as_de = 1\nname = hand.csv\n");
    put_stores("", object(naming(u"targetsCsvPath", imported("t.csv"))).insert(1, R"("uid":"x","targetSource":"csv",)"),
               "");
    CHECK(add_now(&library, *backup).systems == 1);
    CHECK(path_in(library, Store::Systems, kSystem, u"groupCsvPath").find("/hand.csv") != std::string::npos);
    return 0;
}

namespace {

/* The step of a change of the imports that is played with. */
int g_moves;
bool g_has_lock;
int g_synced;

/* Something comes to the place of the second file, and the first one cannot be taken back. */
dsd_app_import_fate
occupied(dsd_app_import_step step, const char* /*from*/, const char* to) {
    if (step == DSD_APP_IMPORT_STEP_MOVE && ++g_moves == 2) {
        put_text(to, "somebody else's");
    }
    errno = EIO;
    return step == DSD_APP_IMPORT_STEP_BACK ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
}

/* A bundle is synced before the lock is there. */
dsd_app_import_fate
synced(dsd_app_import_step step, const char* from, const char* /*to*/) {
    if (step == DSD_APP_IMPORT_STEP_SYNC && std::string(from).find(".staging") != std::string::npos) {
        CHECK(!g_has_lock);
        ++g_synced;
    }
    return DSD_APP_IMPORT_STEP_GO;
}

} // namespace

/* What the files of others, and what is in a bundle, have to do with it. */
int
adding_files() {
    make_library();
    share();
    Library library(kPatientMs);
    /* A list here names a file that is gone: the backup's, called the same, does not become that. */
    std::shared_ptr<const Backup> backup = stage(one_system());
    put_text(imported("t.csv"),
             std::string(kTargets) + ",options\na,p25-trunk,851012500,,,,,-G \"County group.csv\"\n");
    put_text(imported("t.csv") + ".rr", "kind = targets\nsid = 0\n");
    const auto name_list = [&]() {
        put_stores("",
                   object(naming(u"targetsCsvPath", imported("t.csv"))).insert(1, R"("uid":"x","targetSource":"csv",)"),
                   "");
    };
    name_list();
    CHECK(add_now(&library, *backup).systems == 1 && !is_there(imported("County group.csv")));
    CHECK(text_at(path_in(library, Store::Systems, kSystem, u"groupCsvPath")) == kGroups);

    /* Half of a RadioReference pair that comes in alone does not become the half of another one. */
    empty_library();
    put_text(imported("County chan.csv"), kMap);
    put_text(imported("County chan.csv") + ".rr", "kind = chan\nsid = 7\nsite_ids = 2\n");
    CHECK(add_now(&library, *backup).systems == 1);
    const std::string half = path_in(library, Store::Systems, kSystem, u"groupCsvPath");
    CHECK(half.substr(half.rfind('/') + 1) == "County (2) group.csv");

    /* A file of the user's own is where no list names one, in a bundle: whether the file that a list here names is there,
       which can go at any moment, or that list cannot be read. */
    empty_library();
    Parts own;
    own["files/imports/group.csv"] = "theirs";
    own["stores/imported_files.json"] = "[{'path':'/r/imports/group.csv','name':'group.csv','type':'group'}]";
    backup = stage(own);
    put_text(imported("t.csv"), std::string(kTargets) + ",options\na,p25-trunk,851012500,,,,,-G group.csv\n");
    put_text(imported("t.csv") + ".rr", "kind = targets\nsid = 0\n");
    put_text(imported("group.csv"), "mine");
    name_list();
    CHECK(add_now(&library, *backup).status == Status::Ok && text_at(imported("group.csv")) == "mine");
    CHECK(text_at(called("group.csv")) == "theirs" && called("group.csv").find("/bundles/") != std::string::npos);
    empty_library();
    put_text(imported("t.csv"), "no list");
    put_text(imported("t.csv") + ".rr", "kind = targets\nsid = 0\n");
    name_list();
    CHECK(add_now(&library, *backup).status == Status::Ok);
    CHECK(text_at(called("group.csv")) == "theirs" && !is_there(imported("group.csv")));

    /* A record here without an id that comes to be named gets one that lasts. */
    empty_library();
    Parts named;
    named["stores/saved_systems.json"] = "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one'}]";
    named["stores/scan_lists.json"] = "[{'uid':'m','name':'m','entries':[{'uid':'e','kind':'system','systemUid':"
                                      "'0a0b0c0d-0000-4000-8000-000000000001'}]}]";
    backup = stage(named);
    put_stores(R"({"name":"one"})", "", "");
    const AddPlan lists = library.plan_add(*backup);
    CHECK(AddPlan::added(lists.systems) == 0 && AddPlan::added(lists.scan_lists) == 1);
    CHECK(library.add_all(*backup, lists).status == Status::Ok);
    {
        Library next(kPatientMs);
        CHECK(next.load() == Status::Ok && next.rows(Store::Systems).size() == 1);
        const dsd_library::StoredScanList list = dsd_library::read_scan_list(next.rows(Store::ScanLists).at(0).fields);
        CHECK(list.entries.at(0).system_uid == next.rows(Store::Systems)[0].uid);
    }

    /* A bundle is used again as it was compared: a file in it that is another one by the time the lock is held counts. */
    empty_library();
    backup = stage(small_backup());
    CHECK(add_now(&library, *backup).status == Status::Ok);
    std::string list = path_in(library, Store::ScanLists, "l", u"targetsCsvPath");
    const std::string companion = list.substr(0, list.rfind('/')) + "/r1/0.csv";
    put_stores("", "", "");
    for (const bool goes : {false, true}) {
        const AddPlan plan = library.plan_add(*backup);
        CHECK(plan.status == Status::Ok && AddPlan::added(plan.files) == 0 && AddPlan::added(plan.scan_lists) == 1);
        AddedAll added;
        (void)change_while(
            [&]() {
                added = library.add_all(*backup, plan);
                return Saved();
            },
            [&]() {
                if (goes) {
                    CHECK(dsd_remove_file(companion.c_str()) == 0);
                } else {
                    put_text(companion, "channel,frequency\n1,460000000\n");
                }
            });
        CHECK(added.status == Status::Clash && added.scan_lists == 0 && AddPlan::added(added.plan.files) == 1);
        put_text(companion, kMap);
    }
    CHECK(add_now(&library, *backup).status == Status::Ok && count_imports() == 3);

    /* A file in the folder of a bundle without a record is no import, whatever else is there. */
    empty_library();
    Parts parts;
    parts["files/imports/hand.csv"] = "x";
    parts["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','groupCsvPath':'/r/imports/hand.csv'}]";
    backup = stage(parts);
    CHECK(dsd_library::make_folders(imported("bundles/b9")) == 0);
    put_text(imported("bundles/b9/hand.csv"), "x");
    (void)library_folder_link(imported("bundles/b9").c_str(), imported("bundles/b9/link").c_str());
    put_stores(object(naming(u"groupCsvPath", imported("bundles/b9/hand.csv")))
                   .insert(1, "\"uid\":\"" + std::string(kSystem) + "\",\"name\":\"one\","),
               "", "");
    AddPlan plan = library.plan_add(*backup);
    CHECK(plan.status == Status::Ok && AddPlan::versions(plan.systems) == 1);
    library_folder_empty(imported("bundles/b9/link").c_str());

    /* A map that is damaged, and one that names a file which is not in the backup, keep nothing from coming in. They are as
       they were, and the file here that is called the same is not taken for the one that is missing. */
    empty_library();
    const std::string names_keys = "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n";
    parts.clear();
    const std::string damaged = std::string("channel,frequency\n1,4500") + '\0' + "000\n";
    parts["files/imports/damaged.csv"] = damaged;
    parts["files/imports/map.csv"] = names_keys;
    parts["stores/imported_files.json"] = "[{'path':'/r/imports/damaged.csv','name':'damaged.csv','type':'chan'},"
                                          "{'path':'/r/imports/map.csv','name':'map.csv','type':'chan'}]";
    parts["stores/saved_systems.json"] =
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'one','chanCsvPath':'/r/imports/damaged.csv'},"
        "{'uid':'0a0b0c0d-0000-4000-8000-000000000002','name':'two','chanCsvPath':'/r/imports/map.csv'}]";
    backup = stage(parts);
    put_text(imported("keys.csv"), "keyid,value\n02,ABCDE\n");
    put_text(imported("keys.csv") + ".rr", "kind = keysHex\nsid = 0\n");
    CHECK(add_now(&library, *backup).systems == 2 && count_imports() == 3);
    std::string map = path_in(library, Store::Systems, kSystem, u"chanCsvPath");
    CHECK(text_at(map) == damaged && map.find("/bundles/") != std::string::npos);
    map = path_in(library, Store::Systems, kSecond, u"chanCsvPath");
    CHECK(text_at(map) == names_keys && !is_there(map.substr(0, map.rfind('/')) + "/keys.csv"));
    CHECK(library.plan_add(*backup).is_empty());

    /* Records without an id get none by the question alone. */
    empty_library();
    put_text(store_file(Store::ScanLists), R"([{"name":"no id"}])");
    CHECK(library.plan_add(*backup).status == Status::Ok);
    CHECK(text_at(store_file(Store::ScanLists)) == R"([{"name":"no id"}])");
    empty_library();

    /* The disk's time is not taken with the lock held. */
    backup = stage(small_backup());
    plan = library.plan_add(*backup);
    g_synced = 0;
    g_has_lock = false;
    {
        const Steps steps([](FileStep step, int /*number*/) {
            g_has_lock = g_has_lock || step == FileStep::Locked;
            return StepFate::Go;
        });
        dsd_app_import_change_steps_for_test(synced);
        CHECK(library.add_all(*backup, plan).status == Status::Ok && g_synced == 2);
        dsd_app_import_change_steps_for_test(nullptr);
    }

    /* What could not be put back is said, and nothing more is tried. */
    empty_library();
    plan = library.plan_add(*backup);
    g_moves = 0;
    dsd_app_import_change_steps_for_test(occupied);
    const AddedAll added = library.add_all(*backup, plan);
    dsd_app_import_change_steps_for_test(nullptr);
    CHECK(added.status == Status::Failed && added.left.count > 0 && added.profiles == 0 && g_moves == 2);
    CHECK(added.plan.status != Status::Ok);
    return 0;
}

/* ---- Another program ---- */

/* Adds a file, or writes over one, as another program does. */
bool
obey_adding(Library* library, const std::vector<std::string>& order, Status* answer) {
    if (order[0] != "add-backup") {
        return false;
    }
    const std::shared_ptr<const Backup> backup = dsd_library::read_backup(staged_folder(), kRoot);
    CHECK(backup != nullptr);
    *answer = add_now(library, *backup).status;
    return true;
}

int
adding_beside() {
    make_library();
    std::shared_ptr<const Backup> backup = stage(whole_backup());
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto fresh = [&]() {
        empty_library();
        const AddPlan plan = library.plan_add(*backup);
        CHECK(plan.status == Status::Ok && !plan.is_empty());
        return plan;
    };
    /* @p meanwhile happens once, after this was worked out and staged and before the lock is asked for. */
    const auto add_while = [&](const AddPlan& plan, const std::function<void()>& meanwhile) {
        AddedAll added;
        (void)change_while(
            [&]() {
                added = library.add_all(*backup, plan);
                return Saved();
            },
            meanwhile);
        return added;
    };

    /* Something that has nothing to do with it. */
    AddPlan plan = fresh();
    const auto unrelated = [&]() {
        CHECK(peer.add(Store::Systems, "0a0b0c0d-0000-4000-8000-00000000000f", R"({"name":"other"})") == Status::Ok);
    };
    AddedAll added = add_while(plan, unrelated);
    CHECK(added.status == Status::Ok && library.rows(Store::Systems).size() == 3 && count_imports() == kImports);
    CHECK(library.plan_add(*backup).is_empty());

    /* The names are taken by another import: others, then. */
    plan = fresh();
    added = add_while(plan, [&]() {
        CHECK(peer.ask("import", Store::Systems, "County chan.csv", "") == Status::Ok);
        CHECK(peer.ask("import", Store::Systems, "own.csv", "") == Status::Ok);
    });
    CHECK(added.status == Status::Ok && text_at(imported("County chan.csv")) == "imported");
    CHECK(text_at(imported("County (2) chan.csv")) == kMap && text_at(imported("County (2) group.csv")) == kGroups);
    CHECK(count_imports() == kImports + 2 && left_staged() == 0 && library.plan_add(*backup).is_empty());

    /* The other one adds the same backup: there is nothing left to do, and the user is told so. */
    plan = fresh();
    added = add_while(plan, [&]() { CHECK(peer.ask("add-backup", Store::Systems, "", "") == Status::Ok); });
    CHECK(added.status == Status::Clash && added.plan.is_empty() && added.systems == 0);
    check_all_there(&library, *backup);

    /* A record that was here is changed, removed or, with the file it names, another one. */
    Parts parts = whole_backup();
    change(&parts["stores/saved_systems.json"], "851.0125", "852.0125");
    const std::shared_ptr<const Backup> next = stage(parts);
    const auto changed_while = [&](const std::function<void()>& meanwhile, std::size_t expected) {
        const AddPlan agreed = library.plan_add(*next);
        const std::string before = text_at(store_file(Store::ScanLists));
        const int imports = count_imports();
        AddedAll out;
        (void)change_while(
            [&]() {
                out = library.add_all(*next, agreed);
                return Saved();
            },
            meanwhile);
        CHECK(out.status == Status::Clash && out.systems == 0 && out.plan.status == Status::Ok);
        CHECK(AddPlan::added(agreed.systems) == 1);
        CHECK(AddPlan::added(out.plan.systems) == expected && left_staged() == 0);
        CHECK(text_at(store_file(Store::ScanLists)) == before && count_imports() == imports);
        empty_library();
        CHECK(add_now(&library, *backup).status == Status::Ok);
    };
    changed_while([&]() { CHECK(peer.save(Store::Systems, kSecond, R"({"name":"2"})") == Status::Ok); }, 2);
    changed_while([&]() { CHECK(peer.remove(Store::Systems, kSecond) == Status::Ok); }, 2);
    changed_while([&]() { CHECK(peer.save(Store::Profiles, "p", R"({"force":1})") == Status::Ok); }, 2);
    /* Only the lock shows a file that is another one: the stores are what they were. */
    const std::string map = path_in(library, Store::Systems, kSecond, u"chanCsvPath");
    changed_while([&]() { put_text(map, "channel,frequency\n1,460000000\n"); }, 2);

    /* The same before every step up to the lock: a name that is taken, a record that comes in, and a file that was here
       and is another one. */
    const std::shared_ptr<const Backup> one = stage(one_system());
    const auto take_name = [&]() { CHECK(peer.ask("import", Store::Systems, "County group.csv", "") == Status::Ok); };
    const auto change_file = []() { /* in its place: it can be open just now */
                                    std::FILE* const fp = dsd_fopen_private(imported("County group.csv").c_str(), "wb");
                                    CHECK(fp != nullptr && std::fputs("another one\n", fp) >= 0
                                          && std::fclose(fp) == 0);
    };
    /* It begins with a load, which holds the lock for each of its steps. */
    int loading = 0;
    {
        const AllSteps steps([](int /*step*/, bool /*changes*/) { return StepFate::Go; });
        CHECK(library.load() == Status::Ok);
        loading = AllSteps::count();
    }
    const std::vector<std::function<void()>> all = {take_name, unrelated, change_file};
    for (std::size_t which = 0; which < all.size(); ++which) {
        bool happened = true;
        int number = loading;
        for (; happened; ++number) {
            empty_library();
            peer.let_go(); /* it waits for a word only so long */
            if (which == 2) {
                put_text(imported("County group.csv"), kGroups);
                put_text(imported("County group.csv") + ".rr",
                         "kind = group\nsid = 7\nsite_ids = 1\npartial_enc_as_de = 1\n");
            }
            plan = library.plan_add(*one);
            CHECK(plan.status == Status::Ok && AddPlan::added(plan.files) == (which == 2 ? 0U : 1U));
            happened = false;
            {
                const AllSteps steps([&](int step, bool /*changes*/) {
                    if (step == number && !AllSteps::is_locked()) {
                        happened = true;
                        all[which]();
                    }
                    return StepFate::Go;
                });
                added = library.add_all(*one, plan);
            }
            CHECK(added.status == Status::Ok || (which == 2 && added.status == Status::Clash && added.systems == 0));
            CHECK(added.status == Status::Ok || add_now(&library, *one).status == Status::Ok);
            check_nothing_dangles(&library);
            CHECK(library.plan_add(*one).is_empty() && count_imports() == 1 + (happened && which != 1 ? 1 : 0));
        }
        CHECK(number > loading + 5);
    }

    /* A program that is just starting counts as using every file. It is waited for, but not for ever, also by one who
       waits for nothing else. */
    empty_library();
    plan = library.plan_add(*one);
    (void)peer.ask("begin-session", Store::Systems, "", "");
    {
        Library starting(0);
        std::uint64_t slept_ns = 0;
        library_folder_stop_clock(1);
        CHECK(starting.add_all(*one, plan).status == Status::Busy);
        CHECK(library_folder_sleeps(&slept_ns) > 10 && slept_ns >= 4900000000U && slept_ns < 6000000000U);
        library_folder_stop_clock(0);
    }
    (void)peer.ask("end-session", Store::Systems, "", "");
    CHECK(count_imports() == 0 && left_staged() == 0);

    backup = stage(whole_backup());

    /* It has started by the second try. */
    plan = fresh();
    int asked = 0;
    {
        const Steps steps([&](FileStep step, int /*number*/) {
            if (step == FileStep::Lock) {
                (void)peer.ask(asked == 0   ? "begin-session"
                               : asked == 1 ? "end-session"
                                            : "let-go",
                               Store::Systems, "", "");
                ++asked;
            }
            return StepFate::Go;
        });
        added = library.add_all(*backup, plan);
    }
    CHECK(added.status == Status::Ok && asked >= 2);
    check_all_there(&library, *backup);

    /* Another library, and a lock that is not given back. */
    plan = fresh();
    put_text(at(std::string("library") + kSeparator + "mark"), kOtherMark);
    CHECK(library.add_all(*backup, plan).status == Status::OtherLibrary && count_imports() == 0);
    make_library();
    plan = fresh();
    peer.hold_lock();
    library_folder_limit_waits(1);
    library_folder_stop_clock(1);
    Library hasty(0);
    CHECK(hasty.add_all(*backup, plan).status == Status::Busy && hasty.plan_add(*backup).status == Status::Busy);
    /* However often it is tried, all waits end together. */
    Library slow(4000);
    library_folder_forget_waits();
    CHECK(slow.plan_add(*backup).status == Status::Busy && library_folder_waited_once());
    library_folder_stop_clock(0);
    library_folder_limit_waits(0);
    peer.let_go();
    CHECK(count_imports() == 0 && left_staged() == 0);
    return 0;
}

/* ---- Every step stopped, and every step failing ---- */

int
adding_stops() {
    make_library();
    CHECK(stage(small_backup()) != nullptr);
    empty_library();
    int number = 0;
    int stopped = 0;
    do {
        stopped = run_part("add-until", std::to_string(number++));
        CHECK(stopped == 0 || stopped == kStopped);
        library_folder_await_slots();
    } while (stopped != 0);
    CHECK(number > 15);
    return 0;
}

namespace {

/* What is left when each step in turn ends as @p fate, and that adding again finishes it. */
void
check_failures(StepFate fate) {
    make_library();
    const std::shared_ptr<const Backup> backup = stage(small_backup());
    share();
    int failed = 0;
    int in_part = 0;
    int unnamed = 0;
    int count = 0;
    for (int number = 0; number <= count; ++number) {
        empty_library();
        Library library(kPatientMs);
        const AddPlan plan = library.plan_add(*backup);
        AddedAll added;
        {
            const AllSteps steps(
                [number, fate](int at, bool /*changes*/) { return at == number ? fate : StepFate::Go; });
            added = library.add_all(*backup, plan);
            count = std::max(count, AllSteps::count());
        }
        check_nothing_dangles(&library);
        CHECK(files_named(".tmp.") == 0);
        /* What the answer says is in. */
        CHECK(library.rows(Store::Profiles).size() == added.profiles);
        CHECK(library.rows(Store::Systems).size() == added.systems);
        CHECK(library.rows(Store::ScanLists).size() == added.scan_lists);
        CHECK(added.systems == 0 || added.profiles == 1);
        CHECK(added.scan_lists == 0 || added.systems == 1);
        if (added.status == Status::Ok) {
            CHECK(added.scan_lists == 1);
        } else {
            /* The files are all there or none is, whether a record names them yet or not. */
            CHECK(added.status == Status::Failed || (added.status == Status::CannotRead && added.profiles == 0));
            const int files = count_whole_files();
            CHECK(files == 3 || (files == 0 && added.profiles == 0));
            unnamed += files == 3 && added.scan_lists == 0 ? 1 : 0;
            failed += 1;
            in_part += added.profiles == 1 ? 1 : 0;
            (void)dsd_remove_tree(imported(".staging").c_str()); /* the step that failed can be that */
            CHECK(add_now(&library, *backup).status == Status::Ok);
        }
        (void)dsd_remove_tree(imported(".staging").c_str());
        /* Each record once, and every file whole. */
        check_nothing_dangles(&library);
        CHECK(library.rows(Store::Profiles).size() == 1 && library.rows(Store::Systems).size() == 1);
        CHECK(library.rows(Store::ScanLists).size() == 1 && count_whole_files() == 3);
    }
    CHECK(count > 25);
    CHECK(failed >= (fate == StepFate::Fail ? 15 : 5));
    CHECK(fate != StepFate::Fail || (in_part >= 2 && unnamed >= 3));
}

} // namespace

int
adding_failures() {
    check_failures(StepFate::Fail);
    return 0;
}

/* The step is done, and the system says that it is not. */
int
adding_told_failed() {
    check_failures(StepFate::DoneButFails);
    const std::shared_ptr<const Backup> backup = stage(small_backup());

    /* Nobody can tell whether a store is saved: the files stay. */
    empty_library();
    Library library(kPatientMs);
    const AddPlan plan = library.plan_add(*backup);
    int replaced = 0;
    AddedAll added;
    {
        const Steps steps([&replaced](FileStep step, int /*number*/) {
            replaced += step == FileStep::Replace ? 1 : 0;
            errno = EIO;
            return replaced == 2 && (step == FileStep::Replace || step == FileStep::Read) ? StepFate::Fail
                                                                                          : StepFate::Go;
        });
        added = library.add_all(*backup, plan);
    }
    CHECK(added.status == Status::MaybeSaved && added.profiles == 1 && added.systems == 0 && count_imports() == 3);
    CHECK(add_now(&library, *backup).status == Status::Ok);
    check_all_there(&library, *backup);
    return 0;
}

int
adding_part(const std::string& name, const std::string& word) {
    return name == "add-until" ? add_until(word) : -1;
}

/* ---- What is not added ---- */

int
adding_refused() {
    const std::shared_ptr<const Backup> backup = stage(whole_backup());
    make_library();
    Library library(kPatientMs);
    CHECK(library.plan_add(*backup).status == Status::NotShared);
    CHECK(library.add_all(*backup, AddPlan()).status == Status::NotShared);
    share();
    /* Not what was agreed to. */
    AddPlan plan = library.plan_add(*backup);
    plan.systems[0] = Fate::Here;
    const AddedAll added = library.add_all(*backup, plan);
    CHECK(added.status == Status::Clash && AddPlan::added(added.plan.systems) == 2 && count_imports() == 0);
    /* A damaged store is kept beside the new one; one that cannot be read is not replaced. */
    put_text(store_file(Store::Systems), "no store");
    const AddedAll repaired = add_now(&library, *backup);
    CHECK(repaired.status == Status::Ok && repaired.kept_as == "saved_systems.json.unreadable-1");
    CHECK(text_at(at(std::string("library") + kSeparator + repaired.kept_as)) == "no store");
    put_text(store_file(Store::ScanLists), std::string(std::size_t{17} * 1024 * 1024, ' '));
    CHECK(library.plan_add(*backup).status == Status::CannotRead);
    CHECK(library.add_all(*backup, plan).status == Status::CannotRead);

    /* A list that names a file of another bundle comes in as it is, with that file as the import that it is, and the
       user is told its name. */
    put_stores("", "", "");
    empty_library();
    Parts crossed = whole_backup();
    change(&crossed["files/imports/bundles/b1/targets.csv"], "r1/0.csv", "../b2/r2/0.csv");
    const std::shared_ptr<const Backup> cut_off = stage(crossed, "crossed");
    plan = library.plan_add(*cut_off);
    CHECK(plan.status == Status::Ok && plan.cut_off_lists == std::vector<std::string>({"My targets.csv"}));
    CHECK(library.add_all(*cut_off, plan).plan.cut_off_lists == plan.cut_off_lists && count_imports() == kImports);
    CHECK(text_at(called("My targets.csv")) == crossed["files/imports/bundles/b1/targets.csv"]);
    plan = library.plan_add(*cut_off);
    CHECK(plan.is_empty() && plan.cut_off_lists.empty()); /* told once */
    /* The one that is here is used for a scan list that comes in: that may not find the file either. */
    CHECK(library.remove(Store::ScanLists, Row(*library.find(Store::ScanLists, u"l"))).status == Status::Ok);
    plan = library.plan_add(*cut_off);
    CHECK(AddPlan::added(plan.files) == 0 && plan.cut_off_lists == std::vector<std::string>({"My targets.csv"}));
    CHECK(library.plan_add(*backup).cut_off_lists.empty());

    /* What is no backup that was checked. */
    const auto damaged = [](const char* part, const char* from, const char* to) {
        Parts parts = whole_backup();
        change(&parts[part], from, to);
        return stage(parts) == nullptr;
    };
    CHECK(damaged("stores/saved_systems.json", "[", "{") && damaged("stores/imported_files.json", "[", "{"));
    CHECK(damaged("stores/saved_systems.json", "000000000002", "000000000001"));
    CHECK(damaged("stores/saved_systems.json", "/r/imports/map.csv", "/r/imports/no.csv"));
    CHECK(damaged("stores/saved_systems.json", "/r/imports/map.csv", "/elsewhere/map.csv"));
    CHECK(damaged("stores/imported_files.json", "/r/imports/own_1.csv", "/r/imports/no.csv"));
    CHECK(damaged("stores/imported_files.json", "'type':'keysDec'", "'type':'newer'"));
    const std::shared_ptr<const Backup> empty = stage({{"stores/scan_lists.json", "[]"}});
    CHECK(empty != nullptr);
    /* What only a field names that does not count now, for its list has entries, is not left behind without a word. */
    put_stores("", "", "");
    empty_library();
    Parts unused = whole_backup();
    unused["files/imports/unused.csv"] = kTargets;
    change(&unused["stores/scan_lists.json"], "'name':'m',", "'name':'m','targetsCsvPath':'/r/imports/unused.csv',");
    CHECK(add_now(&library, *stage(unused)).status == Status::Ok && count_imports() == kImports + 1);
    CHECK(text_at(called("unused.csv")) == kTargets);
    /* A file of RadioReference's with a bundle, or a channel map with too many sites, is the user's own here. */
    put_stores("", "", "");
    Parts parts = whole_backup();
    change(&parts["stores/imported_files.json"], "'name':'map.csv',",
           "'name':'map.csv','rrKind':'chan','rrSid':7,'rrSiteIds':'1',");
    std::string sites = "1";
    for (int i = 0; i < 1500; ++i) {
        sites += ",1";
    }
    change(&parts["stores/imported_files.json"], "'type':'chan','rrKind':'chan','rrSid':7,'rrSiteIds':'1'",
           "'type':'chan','rrKind':'chan','rrSid':7,'rrSiteIds':'" + sites + "'");
    const std::shared_ptr<const Backup> odd = stage(parts);
    CHECK(add_now(&library, *odd).status == Status::Ok && library.plan_add(*odd).is_empty());
    (void)dsd_remove_tree(staged_folder().c_str());
    /* The files are gone by now. */
    empty_library();
    CHECK(add_now(&library, *odd).status == Status::Failed && count_imports() == 0 && left_staged() == 0);
    CHECK(library.load() == Status::Ok && library.rows(Store::Systems).empty());
    return 0;
}

/* With too little memory nothing of the backup is taken for new that is here, and nothing is left half way. */
int
adding_memory() {
    if (!can_be_short_of_memory()) {
        return library_folder_not_checked("too little memory: operator new cannot be replaced here");
    }
    make_library();
    share();
    const std::shared_ptr<const Backup> backup = stage(small_backup());
    Library library(kPatientMs);
    CHECK(add_now(&library, *backup).status == Status::Ok);
    bool failed = true;
    long asked = 0;
    for (; failed; asked += 1 + asked / 25) {
        AddPlan plan;
        failed = short_of_memory(asked, [&]() { plan = library.plan_add(*backup); });
        CHECK(plan.status == Status::Failed || plan.status == Status::CannotRead || plan.status == Status::Ok);
        CHECK(plan.status != Status::Ok || plan.is_empty());
    }
    CHECK(asked > 100);
    int refused = 0;
    const auto add_with = [&](long nth) {
        empty_library();
        CHECK(add_now(&library, *backup).status == Status::Ok);
        CHECK(library.remove(Store::ScanLists, Row(*library.find(Store::ScanLists, wide("l")))).status == Status::Ok);
        const AddPlan expected = library.plan_add(*backup);
        AddedAll added;
        const bool was_short = short_of_memory(nth, [&]() { added = library.add_all(*backup, expected); });
        CHECK(added.status != Status::MaybeSaved && added.status != Status::Clash);
        refused += added.status != Status::Ok ? 1 : 0;
        /* The answer says what is in, also when there was no memory left for it. */
        CHECK(added.scan_lists == (added.status == Status::Ok ? 1U : 0U));
        CHECK(added.status != Status::Ok || added.plan.scan_lists == expected.scan_lists);
        check_nothing_dangles(&library);
        CHECK(library.rows(Store::ScanLists).size() == added.scan_lists);
        CHECK(add_now(&library, *backup).status == Status::Ok);
        check_nothing_dangles(&library);
        CHECK(library.plan_add(*backup).is_empty() && library.rows(Store::ScanLists).size() == 1);
        return was_short;
    };
    long enough = 0; /* and then the last ones that are asked for, one by one */
    long too_few = 0;
    for (; add_with(enough); enough += 1 + enough / 4) {
        too_few = enough;
    }
    while (enough - too_few > 1) {
        const long middle = too_few + (enough - too_few) / 2;
        (add_with(middle) ? too_few : enough) = middle;
    }
    for (long nth = std::max(0L, too_few - 8); nth <= too_few; ++nth) {
        CHECK(add_with(nth));
    }
    CHECK(refused > 8);
    return 0;
}

} // namespace library_checks
