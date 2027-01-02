// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_LIBRARY_REMOVED_* and _NAMES_HANDED: imports that go with their records and bundles, who names
 * them and has to agree, what is left by a removal that was stopped or failed at any step, and the names that are
 * taken. Against a second program where that matters. */

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/import_naming.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "stored_json.h"
#include "stored_record_checks.h"
#include "test_env.h"
#include "text_rules.h"

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace library_checks {

namespace {

using dsd_library::FileUser;
using dsd_library::PickedFile;
using dsd_library::Removed;
using Entries = std::vector<dsd_app_import_entry>;
using Names = std::vector<std::string>;
/* As they are written down in a call. */
using Few = std::initializer_list<const char*>;

/* A talkgroup list and a channel map from RadioReference, a target list of the user's own, and one with a bundle. */
constexpr const char* kSiteRecord = "kind = group\nsid = 7\nsite_ids = 1\n";
constexpr const char* kMapRecord = "kind = chan\nsid = 7\nsite_ids = 1\n";
constexpr const char* kTargetsRecord = "kind = targets\nsid = 0\n";
constexpr const char* kBundleRecord = "kind = chan\nsid = 0\nbundle = b1\n";
/* A site from RadioReference, but for the files it names. */
constexpr const char* kSite = R"("rrSid":7,"rrSiteId":1,"siteName":"a")";
constexpr const char* kSiteEnded = R"("rrSid":0,"rrSiteId":0,"siteName":"")";
constexpr const char* kTargets = "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n";
constexpr const char* kMap = "channel,frequency\n1,450000000\n";

/* ---- The folder ---- */

/* The path of the import @p name, written with '/'. */
std::string
here(const std::string& name) {
    std::string out = name;
    std::replace(out.begin(), out.end(), '/', kSeparator);
    return import_file(out);
}

void
put_import(const std::string& name, const std::string& text, const std::string& record) {
    put_text(here(name), text);
    put_text(here(name) + ".rr", record);
}

/* @p path as somebody opens it who expands it. */
std::string
expanding(const std::string& path) {
    return dsd_session::c_text(path_text(path));
}

/* The bundle b1 with the file keys.csv. */
void
put_bundle() {
    for (const char* const folder : {"bundles", "bundles/b1"}) {
        CHECK(dsd_mkdir(here(folder).c_str(), 0700) == 0 || errno == EEXIST);
    }
    put_text(here("bundles/b1/keys.csv"), "keys");
}

bool
is_gone(const std::string& name) {
    return !is_there(here(name)) && !is_there(here(name) + ".rr");
}

bool
is_whole(const std::string& name) {
    return is_there(here(name)) && is_there(here(name) + ".rr");
}

/* How many changes have left a folder. */
int
staged() {
    int count = 0;
    const auto one = [](const char* /*name*/, void* user) {
        ++*static_cast<int*>(user);
        return 0;
    };
    CHECK(!is_there(here(".staging")) || dsd_dir_list_all(here(".staging").c_str(), one, &count) == 0);
    return count;
}

Names
names_of(Few few) {
    Names out;
    std::copy(few.begin(), few.end(), std::back_inserter(out));
    return out;
}

/* The imports @p names as they are now. */
Entries
entries(const Names& names) {
    Entries out;
    for (const std::string& name : names) {
        dsd_app_import_entry entry;
        (void)dsd_app_import_read(here(name).c_str(), &entry);
        out.push_back(entry);
    }
    return out;
}

Entries
entries(Few names) {
    return entries(names_of(names));
}

/* ---- Records ---- */

using Files = std::initializer_list<std::pair<const char16_t*, std::string>>;

/* A file in the temporary folder, outside the config folder. */
std::string
elsewhere(const std::string& name) {
    return library_folder_marks() + std::string(1, kSeparator) + name;
}

/* The record @p uid with @p more members that names @p files, imports unless they are paths. */
std::string
naming_record(const std::string& uid, const std::string& more, Files files) {
    Fields out = fields(R"({"uid":")" + uid + "\"" + (more.empty() ? "" : "," + more) + "}");
    for (const auto& file : files) {
        const std::string& name = file.second;
        const std::string marks = library_folder_marks();
        const bool is_path =
            name.empty() || name[0] == '/' || name[0] == '~' || name.compare(0, marks.size(), marks) == 0;
        out[file.first] = dsd_library::text_json(path_text(is_path ? name : here(name)));
    }
    return object(out);
}

std::string
system_naming(const Files& files, const std::string& more = "", const char* uid = kSystem) {
    return naming_record(uid, more, files);
}

std::string
list_naming(Files files) {
    return naming_record("list", R"("targetSource":"csv")", files);
}

/* Whether the record @p uid is @p text now. */
bool
is_stored(Store store, const std::string& uid, const std::string& text) {
    const std::string now = on_disk(store, uid);
    if (now != object(fields(text))) {
        DSD_FPRINTF(stderr, "stored: %s\n   not: %s\n", now.c_str(), object(fields(text)).c_str());
        return false;
    }
    return true;
}

/* ---- Who names them ---- */

std::string
leaf(const std::string& path) {
    return path.substr(path.find_last_of("/\\") + 1);
}

/* Each of @p users in a line, for comparing: "one groupCsvPath a.csv", then "site", "stays" or "through b.csv". */
Names
said(const std::vector<FileUser>& users) {
    Names out;
    std::transform(users.begin(), users.end(), std::back_inserter(out), [](const FileUser& user) {
        const std::string uid = narrow(user.uid);
        return (uid == kSystem   ? "one"
                : uid == kSecond ? "two"
                                 : uid)
               + " " + narrow(user.key) + " " + leaf(user.file) + (user.ends_site ? " site" : "")
               + (user.can_let_go ? "" : " stays") + (user.through.empty() ? "" : " through " + leaf(user.through));
    });
    return out;
}

bool
says(const std::vector<FileUser>& users, Few lines) {
    const Names now = said(users);
    const Names expected = names_of(lines);
    for (const std::string& line : now) {
        if (now != expected) {
            DSD_FPRINTF(stderr, "said: %s\n", line.c_str());
        }
    }
    return now == expected;
}

std::vector<FileUser>
users_now(Library* library, const Names& names) {
    const Removed asked = library->users_of(entries(names));
    CHECK(asked.status == Status::Ok && asked.files.empty() && !asked.let_go);
    return asked.users;
}

std::vector<FileUser>
users_now(Library* library, Few names) {
    return users_now(library, names_of(names));
}

/* Removes @p names, which whoever names them now has agreed to. */
Removed
remove_agreed(Library* library, const Names& names) {
    return library->remove_files(kMark, entries(names), users_now(library, names));
}

Removed
remove_agreed(Library* library, Few names) {
    return remove_agreed(library, names_of(names));
}

/* Whether @p removed names @p name alone among its files. */
bool
is_about(const Removed& removed, const char* name) {
    return removed.files.size() == 1 && removed.files[0] == here(name);
}

/* The stores and the imports that a refusal must not change. */
std::string
everything() {
    std::string out;
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        out += text_at(store_file(store)) + "\n";
    }
    for (const char* const name : {"a.csv", "b.csv", "bundles/b1/keys.csv", "bundles/b1/a.csv"}) {
        out += text_at(here(name)) + "\n" + text_at(here(name) + ".rr") + "\n";
    }
    return out;
}

/* What is removed at every step: a channel map and a talkgroup list from RadioReference and a target list with a
   bundle, named by two systems and a scan list. */
const Names&
going() {
    static const Names names = names_of({"map.csv", "group.csv", "targets.csv"});
    return names;
}

struct Fixture {
    const char* name;
    const char* text;
    const char* record;
};

constexpr Fixture kGoing[] = {
    {"map.csv", "channel,frequency\n1,450000000\n", "kind = chan\nsid = 7\nsite_ids = 1\n"},
    {"group.csv", "one", "kind = group\nsid = 7\nsite_ids = 1\n"},
    {"targets.csv", "id,type,frequency_hz\na,p25-trunk,851012500\n", "kind = targets\nsid = 0\nbundle = b1\n"}};

void
put_going() {
    put_bundle();
    for (const Fixture& one : kGoing) {
        put_import(one.name, one.text, one.record);
    }
    put_stores(system_naming({{u"chanCsvPath", "map.csv"}, {u"groupCsvPath", "group.csv"}}, kSite) + ","
                   + system_naming({{u"groupCsvPath", "group.csv"}, {u"srcCsvPath", "/s"}}, kSite, kSecond),
               list_naming({{u"targetsCsvPath", "targets.csv"}, {u"groupCsvPath", "group.csv"}}), profile("p", "p25"));
}

/* No record names what is gone, no file is without its record, and a bundle has the one that names it. */
void
check_nothing_dangles() {
    const std::string stores = text_at(store_file(Store::Systems)) + text_at(store_file(Store::ScanLists));
    for (const std::string& name : going()) {
        CHECK(is_there(here(name)) || stores.find(name) == std::string::npos);
        CHECK(is_there(here(name) + ".rr") || !is_there(here(name)));
    }
    CHECK(is_there(here("targets.csv") + ".rr") || !is_there(here("bundles/b1")));
}

void
check_all_gone() {
    CHECK(std::all_of(going().begin(), going().end(), is_gone) && !is_there(here("bundles/b1")));
    CHECK(is_stored(Store::Systems, kSystem, system_naming({{u"chanCsvPath", ""}, {u"groupCsvPath", ""}}, kSiteEnded)));
    CHECK(is_stored(Store::Systems, kSecond,
                    system_naming({{u"groupCsvPath", ""}, {u"srcCsvPath", "/s"}}, kSiteEnded, kSecond)));
    CHECK(is_stored(Store::ScanLists, "list",
                    naming_record("list", R"("entries":[],"isDraft":true,"targetSource":"csv")",
                                  {{u"targetsCsvPath", ""}, {u"groupCsvPath", ""}})));
}

/* Whether all of them are there with what was put in them. */
bool
are_as_put() {
    return text_at(here("bundles/b1/keys.csv")) == "keys"
           && std::all_of(std::begin(kGoing), std::end(kGoing), [](const Fixture& one) {
                  return text_at(here(one.name)) == one.text && text_at(here(one.name) + ".rr") == one.record;
              });
}

/* Who names them, by what is stored now. */
Names
still_naming() {
    Names out;
    if (stored_value(Store::Systems, kSystem, "chanCsvPath") != "\"\"") {
        out = names_of(
            {"one chanCsvPath map.csv site", "one groupCsvPath group.csv site", "two groupCsvPath group.csv site"});
    }
    if (stored_value(Store::ScanLists, "list", "targetsCsvPath") != "\"\"") {
        const Names lists = names_of({"list targetsCsvPath targets.csv", "list groupCsvPath group.csv"});
        out.insert(out.end(), lists.begin(), lists.end());
    }
    return out;
}

/* The paths of @p names. */
Names
paths_of(const Names& names) {
    Names out;
    std::transform(names.begin(), names.end(), std::back_inserter(out), here);
    return out;
}

/* The files that @p removed says are left, as they are now: to ask again. */
Entries
left_by(const Removed& removed) {
    Entries out;
    for (const std::string& path : removed.files) {
        dsd_app_import_entry entry;
        (void)dsd_app_import_read(path.c_str(), &entry);
        out.push_back(entry);
    }
    return out;
}

/* ---- The parts of the second program ---- */

/* Removes them, and is stopped before the step with the number @p word of those that change something. */
int
remove_until(const std::string& word) {
    const int last = std::stoi(word);
    share();
    Library library(kPatientMs);
    const std::vector<FileUser> users = users_now(&library, going());
    const Entries files = entries(going());
    int number = 0;
    const AllSteps steps([last, &number](int /*number*/, bool changes) {
        if (changes && number++ == last) {
            std::_Exit(kStopped);
        }
        return StepFate::Go;
    });
    CHECK(library.remove_files(kMark, files, users).status == Status::Ok);
    return 0;
}

/* The next program: it finds nothing half way, and finishes it. */
int
remove_again(const std::string& /*word*/) {
    share();
    CHECK(staged() == 0);
    check_nothing_dangles();
    Library library(kPatientMs);
    CHECK(library.remove_left_records() == Status::Ok);
    check_nothing_dangles();
    for (const std::string& name : going()) { /* what has a bundle is left for the user */
        const bool bundle = name == "targets.csv" && is_there(here("bundles/b1"));
        CHECK(is_there(here(name)) == is_there(here(name) + ".rr") || bundle);
    }
    CHECK(remove_agreed(&library, going()).status == Status::Ok);
    check_all_gone();
    return 0;
}

/* The second file cannot be moved away, nor the first one back. */
int g_moves;

dsd_app_import_fate
no_way_back(dsd_app_import_step step, const char* /*from*/, const char* /*to*/) {
    const bool fails = step == DSD_APP_IMPORT_STEP_BACK || (step == DSD_APP_IMPORT_STEP_MOVE && ++g_moves == 2);
    errno = EIO;
    return fails ? DSD_APP_IMPORT_STEP_FAIL : DSD_APP_IMPORT_STEP_GO;
}

} // namespace

/* ---- What goes, and who lets go ---- */

int
removed_files() {
    make_library();
    share();
    Library library(kPatientMs);
    /* Two files that several records name, one of them in two fields, and a record that names both. */
    put_import("a.csv", kMap, kMapRecord);
    put_import("b.csv", "one", kSiteRecord);
    put_import("stays.csv", "one", kSiteRecord);
    put_stores(system_naming({{u"chanCsvPath", "a.csv"}, {u"groupCsvPath", "b.csv"}, {u"srcCsvPath", "/s"}},
                             std::string(kSite) + R"(,"avoidSite":true,"name":"n","siteLat":1.5,"hasSitePos":true)")
                   + "," + system_naming({{u"groupCsvPath", "b.csv"}, {u"chanCsvPath", "stays.csv"}}, "", kSecond),
               list_naming({{u"targetsCsvPath", "/t"}, {u"groupCsvPath", "b.csv"}, {u"srcCsvPath", "b.csv"}}),
               profile("p", "p25"));
    const std::vector<FileUser> users = users_now(&library, {"a.csv", "b.csv"});
    CHECK(says(users, {"one chanCsvPath a.csv site", "one groupCsvPath b.csv site", "two groupCsvPath b.csv",
                       "list groupCsvPath b.csv", "list srcCsvPath b.csv"}));
    CHECK(users[0].file == here("a.csv") && users[4].store == Store::ScanLists);
    const Removed removed = library.remove_files(kMark, entries({"a.csv", "b.csv"}), users);
    CHECK(removed.status == Status::Ok && removed.users.empty() && removed.files.empty() && !removed.let_go);
    CHECK(removed.left.count == 0 && is_gone("a.csv") && is_gone("b.csv") && is_whole("stays.csv") && staged() == 0);
    CHECK(
        is_stored(Store::Systems, kSystem,
                  system_naming({{u"chanCsvPath", ""}, {u"groupCsvPath", ""}, {u"srcCsvPath", "/s"}},
                                std::string(kSiteEnded)
                                    + R"(,"avoidSite":false,"name":"n","siteLat":0,"siteLon":0,"hasSitePos":false)")));
    CHECK(is_stored(Store::Systems, kSecond,
                    system_naming({{u"groupCsvPath", ""}, {u"chanCsvPath", "stays.csv"}}, "", kSecond)));
    /* A scan list that still has its targets is none that waits for some. */
    CHECK(is_stored(Store::ScanLists, "list",
                    naming_record("list", R"("entries":[],"targetSource":"csv")",
                                  {{u"targetsCsvPath", "/t"}, {u"groupCsvPath", ""}, {u"srcCsvPath", ""}})));
    CHECK(library.find(Store::Systems, wide(kSystem))->fields == fields(on_disk(Store::Systems, kSystem)));

    /* The user's own talkgroup list came with no site, but any other file did, whoever made it. */
    put_import("a.csv", "one", kOwnRecord);
    put_import("b.csv", kMap, "kind = chan\nsid = 0\n");
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}, kSite) + ","
                   + system_naming({{u"chanCsvPath", "b.csv"}}, kSite, kSecond),
               list_naming({{u"targetsCsvPath", "b.csv"}}), "");
    CHECK(says(users_now(&library, {"a.csv", "b.csv"}),
               {"one groupCsvPath a.csv", "two chanCsvPath b.csv site", "list targetsCsvPath b.csv"}));
    CHECK(remove_agreed(&library, {"a.csv", "b.csv"}).status == Status::Ok && is_gone("a.csv") && is_gone("b.csv"));
    CHECK(is_stored(Store::Systems, kSystem, system_naming({{u"groupCsvPath", ""}}, kSite)));
    CHECK(is_stored(Store::Systems, kSecond, system_naming({{u"chanCsvPath", ""}}, kSiteEnded, kSecond)));
    CHECK(stored_value(Store::ScanLists, "list", "isDraft") == "true");
    CHECK(stored_value(Store::ScanLists, "list", "targetsCsvPath") == "\"\"");

    /* What a list that runs from its entries once ran from is nothing to it. */
    put_import("a.csv", "one", kTargetsRecord);
    const std::string idle = naming_record("list", "", {{u"targetsCsvPath", "a.csv"}});
    put_stores("", idle, "");
    CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Ok && is_gone("a.csv"));
    CHECK(is_stored(Store::ScanLists, "list", idle));

    /* One that is not there at all any more is let go of, with its site: nobody knows what it was. */
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}, kSite), "", "");
    CHECK(says(users_now(&library, {"a.csv"}), {"one groupCsvPath a.csv site"}));
    CHECK(remove_agreed(&library, {"a.csv"}).status == Status::Ok);
    CHECK(is_stored(Store::Systems, kSystem, system_naming({{u"groupCsvPath", ""}}, kSiteEnded)));
    /* None at all is nothing to do. */
    CHECK(library.remove_files(kMark, {}, {}).status == Status::Ok && library.users_of({}).users.empty());
    return 0;
}

/* Only those that the user agreed to lose it, and in the way that was said. */
int
removed_agreed() {
    make_library();
    share();
    Library library(kPatientMs);
    const auto refused = [&](const std::vector<FileUser>& agreed, Few expected) {
        const std::string before = everything();
        const Removed removed = library.remove_files(kMark, entries({"a.csv"}), agreed);
        const bool kept = everything() == before && staged() == 0 && !removed.let_go && removed.files.empty();
        return removed.status == Status::InUse && says(removed.users, expected) && kept
               && std::string(dsd_managed_refusal()).empty();
    };
    const std::string one = system_naming({{u"groupCsvPath", "a.csv"}});
    put_import("a.csv", "one", kSiteRecord);
    put_stores(one, "", "");
    const std::vector<FileUser> agreed = users_now(&library, {"a.csv"});
    /* Nobody was asked about: Add sites. */
    CHECK(refused({}, {"one groupCsvPath a.csv"}));
    /* Somebody else names it by now. The answer has all of them, for the next question. */
    put_stores(one + "," + system_naming({{u"groupCsvPath", "a.csv"}}, "", kSecond), "", "");
    CHECK(refused(agreed, {"one groupCsvPath a.csv", "two groupCsvPath a.csv"}));
    put_stores(one, list_naming({{u"targetsCsvPath", "/t"}, {u"srcCsvPath", "a.csv"}}), "");
    CHECK(refused(agreed, {"one groupCsvPath a.csv", "list srcCsvPath a.csv"}));
    /* The same one in another field, or in a second one, or with a site that it has not lost in the question. */
    put_stores(system_naming({{u"srcCsvPath", "a.csv"}}), "", "");
    CHECK(refused(agreed, {"one srcCsvPath a.csv"}));
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}, {u"srcCsvPath", "a.csv"}}), "", "");
    CHECK(refused(agreed, {"one groupCsvPath a.csv", "one srcCsvPath a.csv"}));
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}, kSite), "", "");
    CHECK(refused(agreed, {"one groupCsvPath a.csv site"}));
    /* The question was about another file that it named then. */
    put_import("b.csv", "one", kSiteRecord);
    put_stores(system_naming({{u"groupCsvPath", "b.csv"}}), "", "");
    const std::vector<FileUser> other = users_now(&library, {"b.csv"});
    put_stores(one, "", "");
    CHECK(refused(other, {"one groupCsvPath a.csv"}));
    /* A record of the same id in another store is another record. */
    put_stores("", naming_record("list", R"("targetSource":"csv")", {{u"groupCsvPath", "a.csv"}}), "");
    std::vector<FileUser> mixed = users_now(&library, {"a.csv"});
    CHECK(mixed.size() == 1);
    mixed[0].store = Store::Systems;
    CHECK(refused(mixed, {"list groupCsvPath a.csv"}));
    /* A profile never lets go, whatever was agreed: by a field, and by what an option of its compiled form has. */
    Fields named = fields(profile("p", "p25"));
    named[u"mappingCsvPath"] = dsd_library::text_json(path_text(here("a.csv")));
    put_stores("", "", object(named));
    CHECK(refused(users_now(&library, {"a.csv"}), {"p mappingCsvPath a.csv stays"}));
    const auto option = dsd_library::text_json(u"--dmr-vertex-ks-csv");
    const auto file = dsd_library::text_json(path_text(here("a.csv")));
    const auto joined = dsd_library::text_json(u"--dmr-vertex-ks-csv=" + path_text(here("a.csv")));
    /* The decoder takes the last of several, behind the option or in one with it. */
    for (const bool twice : {false, true}) {
        for (const bool in_one : {false, true}) {
            std::vector<dsd_library::Json> arguments;
            if (twice) {
                arguments.push_back(option);
                arguments.push_back(dsd_library::text_json(u"/elsewhere.csv"));
            }
            arguments.push_back(in_one ? joined : option);
            if (!in_one) {
                arguments.push_back(file);
            }
            named = fields(profile("p", "p25"));
            Fields form = dsd_library::members_of(named.at(u"compiled"));
            form[u"decryptionVendorArgs"] = dsd_library::list_json(arguments);
            named[u"compiled"] = dsd_library::object_json(form);
            put_stores("", "", object(named));
            CHECK(refused(users_now(&library, {"a.csv"}), {"p compiled a.csv stays"}));
        }
    }
    /* Who named it through a list before, which cannot let go, has not agreed to lose it as the list itself. */
    const std::string direct = list_naming({{u"targetsCsvPath", "a.csv"}});
    put_import("a.csv", kTargets, kTargetsRecord);
    put_stores("", direct, "");
    std::vector<FileUser> indirect = users_now(&library, {"a.csv"});
    CHECK(says(indirect, {"list targetsCsvPath a.csv"}));
    indirect[0].through = here("old.csv");
    CHECK(refused(indirect, {"list targetsCsvPath a.csv"}));
    indirect[0].through.clear();
    indirect[0].can_let_go = false;
    CHECK(refused(indirect, {"list targetsCsvPath a.csv"}));
    /* Another library by now, whose records are the same: nobody was asked about those. */
    put_import("a.csv", "one", kSiteRecord);
    put_stores(one, "", "");
    const Removed asked = library.users_of(entries({"a.csv"}));
    CHECK(asked.mark == kMark && asked.users.size() == 1);
    put_text(at(std::string("library") + kSeparator + "mark"), kOtherMark);
    CHECK(library.remove_files(asked.mark, entries({"a.csv"}), asked.users).status == Status::OtherLibrary);
    CHECK(is_whole("a.csv") && is_stored(Store::Systems, kSystem, one));
    CHECK(library.users_of(entries({"a.csv"})).mark == kOtherMark);
    put_text(at(std::string("library") + kSeparator + "mark"), kMark);
    /* Who agreed and names it no more does no harm. Nor has he let go of it when nothing was begun with. */
    put_stores("", "", "");
    CHECK(dsd_remove_tree(here(".staging").c_str()) == 0);
    put_text(here(".staging"), "no folder");
    const Removed failed = library.remove_files(kMark, entries({"a.csv"}), agreed);
    CHECK(failed.status == Status::Failed && !failed.let_go && failed.users.empty() && is_about(failed, "a.csv"));
    CHECK(dsd_remove_file(here(".staging").c_str()) == 0);
    CHECK(library.remove_files(kMark, entries({"a.csv"}), agreed).status == Status::Ok && is_gone("a.csv"));
    return 0;
}

/* One file, however its path is written. */
int
removed_spellings() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::string marks = library_folder_marks();
    const std::string config = leaf(library_folder_config());
    const std::string sep(1, kSeparator);
    const std::string link = marks + sep + "other-name";
    const bool linked = library_folder_link(at("imports").c_str(), link.c_str()) != 0;
    std::vector<std::string> spellings(1, "~/" + config + "/imports/a.csv");
    spellings.push_back(at("imports" + sep + "." + sep + "a.csv"));
    spellings.push_back(at("imports" + sep + "sub" + sep + ".." + sep + "a.csv"));
    put_import("a.csv", "one", kSiteRecord);
    if (is_there(here("A.CSV"))) { /* the file system does not tell them apart */
        spellings.push_back(here("A.CSV"));
        spellings.push_back(at("IMPORTS" + sep + "a.csv"));
    }
    if (linked) {
        spellings.push_back(link + sep + "a.csv");
    }
    for (const std::string& path : spellings) {
        put_import("a.csv", "one", kSiteRecord);
        put_stores(system_naming({{u"groupCsvPath", path}}), "", "");
        CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::InUse && is_whole("a.csv"));
        CHECK(says(users_now(&library, {"a.csv"}), {"one groupCsvPath a.csv"}));
        CHECK(remove_agreed(&library, {"a.csv"}).status == Status::Ok && is_gone("a.csv"));
        CHECK(stored_value(Store::Systems, kSystem, "groupCsvPath") == "\"\"");
    }
    /* So is one that is gone, whose record was left, whatever the case of its letters. */
    spellings.push_back(here("A.CSV"));
    for (const std::string& path : spellings) {
        put_text(here("a.csv") + ".rr", kSiteRecord);
        put_stores(system_naming({{u"groupCsvPath", path}}, kSite), "", "");
        CHECK(says(users_now(&library, {"a.csv"}), {"one groupCsvPath a.csv site"}));
        CHECK(remove_agreed(&library, {"a.csv"}).status == Status::Ok && is_gone("a.csv"));
        CHECK(is_stored(Store::Systems, kSystem, system_naming({{u"groupCsvPath", ""}}, kSiteEnded)));
    }
    /* A name that nobody can place may be the file. It is not let go of, for it may be another one. */
    put_import("a.csv", "one", kSiteRecord);
    put_stores(system_naming({{u"srcCsvPath", "/" + std::string(6000, 'x')}}), "", "");
    const std::vector<FileUser> users = users_now(&library, {"a.csv"});
    CHECK(says(users, {"one srcCsvPath  stays"}));
    CHECK(library.remove_files(kMark, entries({"a.csv"}), users).status == Status::InUse && is_whole("a.csv"));
    /* So is one that is there, or may be, and that nobody can look at. */
    put_text(here("b.csv"), "one");
    put_stores(system_naming({{u"srcCsvPath", "b.csv"}}), "", "");
    CHECK(users_now(&library, {"a.csv"}).empty());
    library_folder_fail_object("b.csv");
    CHECK(says(users_now(&library, {"a.csv"}), {"one srcCsvPath  stays"}));
    CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::InUse && is_whole("a.csv"));
    library_folder_fail_object("");
    if (linked) {
        library_folder_empty(link.c_str());
    }
    return 0;
}

/* What a channel map or a target list has in it is named by who names that. */
int
removed_lists() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::string keyed = "channel,frequency,keys_hex_csv\n1,450000000,a.csv\n";
    const std::string targets = std::string(kTargets) + "t,dmr-trunk,456318750,map.csv,,,\n";
    const auto stays = [&](Few expected) {
        const std::string before = everything();
        const std::vector<FileUser> users = users_now(&library, {"a.csv"});
        const Removed removed = library.remove_files(kMark, entries({"a.csv"}), users);
        return says(users, expected) && removed.status == Status::InUse && says(removed.users, expected)
               && everything() == before;
    };
    put_import("a.csv", "one", "kind = keysHex\nsid = 0\n");
    put_import("map.csv", keyed, "kind = chan\nsid = 0\n");
    put_import("targets.csv", targets, kTargetsRecord);
    put_stores(system_naming({{u"chanCsvPath", "map.csv"}}), "", "");
    CHECK(stays({"one chanCsvPath a.csv stays through map.csv"}));
    /* A target list, whose channel map it is that names the file, and an option of a list. */
    put_stores("", list_naming({{u"targetsCsvPath", "targets.csv"}}), "");
    /* The path of a map in a list is resolved already. When it could be expanded again nobody can tell. */
    const std::string at = std::string(library_folder_marks()) + "/";
    const bool plain = at.find('$') == std::string::npos && at.find("/~/") == std::string::npos;
    CHECK(stays(
        {plain ? "list targetsCsvPath a.csv stays through map.csv" : "list targetsCsvPath  stays through map.csv"}));
    put_text(here("targets.csv"), "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,options\n"
                                  "t,dmr-trunk,456318750,,,,,-G a.csv\n");
    CHECK(stays({"list targetsCsvPath a.csv stays through targets.csv"}));
    /* One that nobody understands may name it. One that is not there names nothing. */
    put_text(here("targets.csv"), "no list\n1\n");
    CHECK(stays({"list targetsCsvPath  stays through targets.csv"}));
    CHECK(dsd_remove_file(here("targets.csv").c_str()) == 0 && users_now(&library, {"a.csv"}).empty());
    /* A list of the user's own elsewhere is not looked at. */
    const std::string own = elsewhere("nowhere.csv");
    put_text(own, "channel,frequency,keys_hex_csv\n1,450000000," + here("a.csv") + "\n");
    put_stores(system_naming({{u"chanCsvPath", own}}), "", "");
    CHECK(users_now(&library, {"a.csv"}).empty());
    /* It does not count when it goes itself. */
    put_stores(system_naming({{u"chanCsvPath", "map.csv"}}), "", "");
    CHECK(says(users_now(&library, {"a.csv", "map.csv"}), {"one chanCsvPath map.csv"}));
    CHECK(remove_agreed(&library, {"a.csv", "map.csv"}).status == Status::Ok && is_gone("a.csv") && is_gone("map.csv"));
    /* One that begins to name the file after it was read, and one that was not there then. */
    for (const bool there : {true, false}) {
        put_import("a.csv", "one", "kind = keysHex\nsid = 0\n");
        put_import("map.csv", kMap, "kind = chan\nsid = 0\n");
        CHECK(there || dsd_remove_file(here("map.csv").c_str()) == 0);
        put_stores(system_naming({{u"chanCsvPath", "map.csv"}}), "", "");
        CHECK(library.load() == Status::Ok);
        Removed removed;
        (void)change_while(
            [&]() {
                removed = library.remove_files(kMark, entries({"a.csv"}), {});
                return Saved();
            },
            [&]() { put_text(here("map.csv"), keyed); });
        CHECK(removed.status == Status::Busy && is_whole("a.csv") && staged() == 0);
        CHECK(stays({"one chanCsvPath a.csv stays through map.csv"}));
    }
    /* One that comes right after it was found missing. */
    CHECK(dsd_remove_file(here("map.csv").c_str()) == 0);
    library_folder_after_absence(
        "map.csv", []() { put_text(here("map.csv"), "channel,frequency,keys_hex_csv\n1,450000000,a.csv\n"); });
    CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Busy && is_whole("a.csv"));
    CHECK(stays({"one chanCsvPath a.csv stays through map.csv"}));
    /* Of two maps the one that a target list names, whose path would make the other's when it is expanded again. */
    CHECK(dsd_test_setenv("DSD_TEST_MAP", "m$DSD_TEST_REST.csv", 1) == 0
          && dsd_test_setenv("DSD_TEST_REST", "ap", 1) == 0);
    put_text(here("map.csv"), kMap);
    put_text(here("m$DSD_TEST_REST.csv"), keyed);
    put_text(here("targets.csv"), std::string(kTargets) + "t,dmr-trunk,456318750,$DSD_TEST_MAP,,,\n");
    put_stores("", list_naming({{u"targetsCsvPath", "targets.csv"}}), "");
    CHECK(stays({"list targetsCsvPath  stays through targets.csv"}));
    /* Also when nothing is at that path, for the other one may be opened then. */
    CHECK(dsd_remove_file(here("m$DSD_TEST_REST.csv").c_str()) == 0);
    CHECK(stays({"list targetsCsvPath  stays through targets.csv"}));
    /* So it is with any file that a list names. */
    put_text(here("map.csv"), "channel,frequency,keys_hex_csv\n1,450000000,$DSD_TEST_MAP\n");
    put_stores(system_naming({{u"chanCsvPath", "map.csv"}}), "", "");
    CHECK(stays({"one chanCsvPath  stays through map.csv"}));
    return 0;
}

/* A bundle goes with its import when no other record has it, and not while somebody names a file in it. */
int
removed_bundles() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::string keyed = "channel,frequency,keys_hex_csv\n1,450000000,";
    const auto fresh = [&](const std::string& name) {
        put_bundle();
        put_import(name, keyed + (name == "a.csv" ? "bundles/b1/keys.csv\n" : "keys.csv\n"), kBundleRecord);
        put_stores(system_naming({{u"chanCsvPath", name}}), "", "");
    };
    for (const char* const name : {"a.csv", "bundles/b1/a.csv"}) {
        fresh(name);
        /* What it has in it itself is nobody's when it goes. */
        CHECK(says(users_now(&library, {name}), {"one chanCsvPath a.csv"}));
        CHECK(remove_agreed(&library, {name}).status == Status::Ok && is_gone(name) && !is_there(here("bundles/b1")));
        CHECK(staged() == 0 && stored_value(Store::Systems, kSystem, "chanCsvPath") == "\"\"");
        /* Somebody names a file in it: by a field, which can let go, and through a list, which cannot. */
        fresh(name);
        put_stores(system_naming({{u"keyCsvPath", here("bundles/b1/keys.csv")}}), "", "");
        CHECK(library.remove_files(kMark, entries({name}), {}).status == Status::InUse && is_whole(name));
        CHECK(says(users_now(&library, {name}), {"one keyCsvPath a.csv"}));
        CHECK(remove_agreed(&library, {name}).status == Status::Ok && !is_there(here("bundles/b1")));
        CHECK(stored_value(Store::Systems, kSystem, "keyCsvPath") == "\"\"");
        fresh(name);
        put_import("b.csv", keyed + "bundles/b1/keys.csv\n", "kind = chan\nsid = 0\n");
        put_stores(system_naming({{u"chanCsvPath", "b.csv"}}), "", "");
        CHECK(says(users_now(&library, {name}), {"one chanCsvPath a.csv stays through b.csv"}));
        CHECK(remove_agreed(&library, {name}).status == Status::InUse && is_whole(name));
        CHECK(is_there(here("bundles/b1/keys.csv")));
        /* A second record has it, picked too or not: it stays, and who names a file in it is nobody's concern. */
        for (const bool both : {false, true}) {
            fresh(name);
            put_import("b.csv", kMap, kBundleRecord);
            put_stores(system_naming({{u"keyCsvPath", here("bundles/b1/keys.csv")}}), "", "");
            CHECK(users_now(&library, {name}).empty());
            const Removed removed = both ? library.remove_files(kMark, entries({"b.csv", name}), {})
                                         : library.remove_files(kMark, entries({name}), {});
            CHECK(removed.status == Status::Ok && is_gone(name));
            CHECK(both ? is_gone("b.csv") : is_whole("b.csv"));
            CHECK(is_stored(Store::Systems, kSystem, system_naming({{u"keyCsvPath", here("bundles/b1/keys.csv")}})));
            CHECK(is_there(here("bundles/b1/keys.csv")) && staged() == 0);
        }
        /* So does it when the second record is the same file, or one that nobody understands. */
        fresh(name);
        put_text(here("b.csv"), kMap);
        (void)dsd_remove_file((here("b.csv") + ".rr").c_str());
        if (dsd_hard_link((here(name) + ".rr").c_str(), (here("b.csv") + ".rr").c_str()) == 0) {
            CHECK(remove_agreed(&library, {name}).status == Status::Ok && is_gone(name) && is_whole("b.csv"));
            CHECK(is_there(here("bundles/b1/keys.csv")));
        }
        fresh(name);
        put_import("b.csv", "one", "no record");
        CHECK(remove_agreed(&library, {name}).status == Status::Ok && is_gone(name) && is_whole("b.csv"));
        CHECK(is_there(here("bundles/b1/keys.csv")));
        CHECK(remove_agreed(&library, {"b.csv"}).status == Status::Ok && is_gone("b.csv"));
    }
    /* Two folders whose names differ in the case of letters are two bundles where the disk has both. */
    fresh("a.csv");
    if (!is_there(here("bundles/B1")) && dsd_mkdir(here("bundles/B1").c_str(), 0700) == 0) {
        put_import("other.csv", kMap, "kind = chan\nsid = 0\nbundle = B1\n");
        CHECK(remove_agreed(&library, {"a.csv"}).status == Status::Ok && is_gone("a.csv"));
        CHECK(!is_there(here("bundles/b1")) && is_there(here("bundles/B1")) && is_whole("other.csv"));
        CHECK(remove_agreed(&library, {"other.csv"}).status == Status::Ok && !is_there(here("bundles/B1")));
    }
    /* A file in it by any path that leads there: another case, a link right into it, one that is gone. */
    const std::string link = elsewhere("other-name");
    std::vector<std::string> spellings(1, here("bundles/b1/gone.csv"));
    spellings.push_back(here("bundles/b1/GONE.csv"));
    spellings.push_back(here("bundles/b1/r1/deep.csv"));
    put_bundle();
    if (is_there(here("BUNDLES"))) {
        spellings.push_back(here("BUNDLES/B1/KEYS.csv"));
    }
    if (library_folder_link(here("bundles/b1").c_str(), link.c_str()) != 0) {
        spellings.push_back(link + kSeparator + "keys.csv");
    }
    for (const std::string& path : spellings) {
        fresh("a.csv");
        CHECK(dsd_mkdir(here("bundles/b1/r1").c_str(), 0700) == 0);
        put_text(here("bundles/b1/r1/deep.csv"), "one");
        put_stores(system_naming({{u"srcCsvPath", path}}), "", "");
        CHECK(says(users_now(&library, {"a.csv"}), {"one srcCsvPath a.csv"}));
        CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::InUse && is_whole("a.csv"));
        CHECK(remove_agreed(&library, {"a.csv"}).status == Status::Ok && !is_there(here("bundles/b1")));
        CHECK(stored_value(Store::Systems, kSystem, "srcCsvPath") == "\"\"");
    }
    library_folder_empty(link.c_str());
    /* Two ids that differ in case can be one bundle, also when the folder of one is not found. */
    fresh("a.csv");
    put_import("b.csv", kMap, "kind = chan\nsid = 0\nbundle = B1\n");
    CHECK(remove_agreed(&library, {"a.csv"}).status == Status::Ok && is_gone("a.csv") && is_whole("b.csv"));
    CHECK(is_there(here("bundles/b1/keys.csv")));
    CHECK(library.remove_files(kMark, entries({"b.csv"}), {}).status == Status::Ok && is_gone("b.csv"));
    /* An import that is gone with its record has no bundle, though its folder is there. */
    put_bundle();
    const std::string names_key = system_naming({{u"keyCsvPath", here("bundles/b1/keys.csv")}});
    put_stores(names_key, "", "");
    CHECK(is_gone("bundles/b1/a.csv") && users_now(&library, {"bundles/b1/a.csv"}).empty());
    CHECK(library.remove_files(kMark, entries({"bundles/b1/a.csv"}), {}).status == Status::Ok);
    CHECK(is_there(here("bundles/b1/keys.csv")) && is_stored(Store::Systems, kSystem, names_key));
    /* Two whose bundle is not there are not in each other's way. */
    CHECK(dsd_remove_tree(here("bundles/b1").c_str()) == 0);
    put_import("a.csv", kMap, kBundleRecord);
    put_import("b.csv", kMap, kBundleRecord);
    CHECK(library.remove_files(kMark, entries({"a.csv", "b.csv"}), {}).status == Status::Ok);
    CHECK(is_gone("a.csv") && is_gone("b.csv"));
    /* Another folder there since it was picked. */
    fresh("a.csv");
    const Entries picked = entries({"a.csv"});
    const std::vector<FileUser> users = users_now(&library, {"a.csv"});
    CHECK(dsd_move_to_free(here("bundles/b1").c_str(), here("bundles/away").c_str(), DSD_PATH_TYPE_DIR) == 0);
    put_bundle();
    const Removed removed = library.remove_files(kMark, picked, users);
    CHECK(removed.status == Status::FileChanged && is_about(removed, "a.csv") && removed.users.empty());
    CHECK(is_whole("a.csv") && is_there(here("bundles/b1/keys.csv")));
    return 0;
}

/* An import that cannot be read goes when nobody names it, and else not, whatever was agreed. */
int
removed_unreadable() {
    make_library();
    share();
    Library library(kPatientMs);
    put_import("a.csv", "one", "no record");
    CHECK(entries({"a.csv"})[0].state == DSD_APP_IMPORT_UNREADABLE);
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}), "", "");
    const std::vector<FileUser> users = users_now(&library, {"a.csv"});
    CHECK(says(users, {"one groupCsvPath a.csv stays"}));
    CHECK(library.remove_files(kMark, entries({"a.csv"}), users).status == Status::InUse && is_whole("a.csv"));
    put_stores("", "", "");
    CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Ok && is_gone("a.csv"));
    /* In a bundle it takes that along. */
    put_bundle();
    put_import("bundles/b1/a.csv", "one", "no record");
    CHECK(library.remove_files(kMark, entries({"bundles/b1/a.csv"}), {}).status == Status::Ok);
    CHECK(!is_there(here("bundles/b1")));
    return 0;
}

int
removed_changed() {
    make_library();
    share();
    Library library(kPatientMs);
    const auto fresh = [&]() {
        put_import("a.csv", "one", kSiteRecord);
        put_import("b.csv", "one", kSiteRecord);
        put_stores(system_naming({{u"groupCsvPath", "a.csv"}, {u"srcCsvPath", "b.csv"}}), "", "");
        CHECK(library.load() == Status::Ok);
    };
    fresh();
    const std::vector<FileUser> users = users_now(&library, {"a.csv", "b.csv"});
    const std::function<void()> changes[] = {
        []() { put_text(here("b.csv"), "imported again"); },
        []() { put_text(here("b.csv") + ".rr", std::string(kSiteRecord) + "system_name = other\n"); },
        []() { CHECK(dsd_remove_file(here("b.csv").c_str()) == 0); },
        []() { CHECK(dsd_remove_file((here("b.csv") + ".rr").c_str()) == 0); }};
    for (const std::function<void()>& change : changes) {
        /* Before it is asked for, and after it was worked out. */
        for (const bool late : {false, true}) {
            fresh();
            const Entries picked = entries({"a.csv", "b.csv"});
            const std::string stores = text_at(store_file(Store::Systems));
            Removed removed;
            const auto remove = [&]() {
                removed = library.remove_files(kMark, picked, users);
                return Saved();
            };
            if (late) {
                (void)change_while(remove, change);
            } else {
                change();
                (void)remove();
            }
            CHECK(removed.status == Status::FileChanged && is_about(removed, "b.csv"));
            CHECK(removed.users.empty() && !removed.let_go && is_whole("a.csv") && staged() == 0);
            CHECK(text_at(store_file(Store::Systems)) == stores);
        }
    }
    /* A file without a record is the user's own, and nothing else than an import is removed. */
    fresh();
    CHECK(dsd_remove_file((here("a.csv") + ".rr").c_str()) == 0);
    Removed removed = library.remove_files(kMark, entries({"a.csv"}), users);
    CHECK(removed.status == Status::Failed && is_there(here("a.csv")) && !removed.let_go);
    CHECK(library.users_of(entries({"a.csv"})).status == Status::Failed);
    static std::string said_in_log; /* the tap keeps it */
    dsd_neo_log_set_tap(
        [](dsd_neo_log_level_t, const char* text, void* ctx) { *static_cast<std::string*>(ctx) += text; },
        &said_in_log);
    for (const std::string& other :
         {store_file(Store::Systems), at("library.lock"), at("imports"), std::string(), elsewhere("nowhere.csv")}) {
        dsd_app_import_entry entry;
        (void)dsd_app_import_read(other.c_str(), &entry);
        CHECK(library.remove_files(kMark, Entries(1, entry), users).status == Status::Failed);
    }
    dsd_neo_log_set_tap([](dsd_neo_log_level_t, const char*, void*) {}, nullptr);
    CHECK(!said_in_log.empty() && said_in_log.find("nowhere") == std::string::npos);
    CHECK(is_there(store_file(Store::Systems)) && is_whole("b.csv"));
    /* The same one twice, which a change cannot take. */
    removed = library.remove_files(kMark, entries({"b.csv", "b.csv"}), users_now(&library, {"b.csv"}));
    CHECK(removed.status == Status::Failed && is_whole("b.csv") && !removed.let_go);
    CHECK(says(removed.users, {"one srcCsvPath b.csv", "one srcCsvPath b.csv"})
          || says(removed.users, {"one srcCsvPath b.csv"}));
    return 0;
}

/* Each who names a file is called what the user calls that very record: a profile can have no id, and two can have one. */
int
removed_names() {
    make_library();
    share();
    Library library(kPatientMs);
    put_import("a.csv", kMap, kSiteRecord);
    const auto path = path_text(here("a.csv"));
    const auto profile_naming = [&path](const std::string& members) {
        Fields made = fields("{" + members + "}");
        made[u"legacyCsvPath"] = dsd_library::text_json(path);
        return object(made);
    };
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}, R"("name":"Kitchen")"), "", "");
    put_text(store_file(Store::Profiles), "[" + profile_naming(R"("label":"Office","name":"not this")") + ","
                                              + profile_naming(R"("uid":"p","label":"First")") + ","
                                              + profile_naming(R"("uid":"p","label":"Second")") + ","
                                              + profile_naming(R"("uid":"q")") + "]");
    const Removed asked = library.users_of(entries({"a.csv"}));
    Names names;
    std::transform(asked.users.begin(), asked.users.end(), std::back_inserter(names), [](const FileUser& user) {
        return narrow(user.uid) == kSystem ? "one " + user.name : narrow(user.uid) + " " + user.name;
    });
    CHECK(asked.status == Status::Ok);
    CHECK((names == Names{"one Kitchen", " Office", "p First", "p Second", "q "}));
    return 0;
}

/* No session uses one, this program's own included, nor a file in the bundle. */
int
removed_in_use() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    put_bundle();
    put_import("a.csv", kMap, kBundleRecord);
    put_import("b.csv", "one", kSiteRecord);
    put_stores(system_naming({{u"groupCsvPath", "b.csv"}}), "", "");
    const auto used = [&](const std::string& by, int own) {
        const std::string before = everything();
        const Removed removed = remove_agreed(&library, {"b.csv", "a.csv"});
        CHECK(removed.status == Status::InUse && removed.users.empty() && is_about(removed, "a.csv"));
        CHECK(std::string(dsd_managed_refusal()).find(by) == 0 && everything() == before && staged() == 0);
        CHECK(dsd_managed_refused_by_own() == own);
    };
    for (const char* const name : {"a.csv", "bundles/b1/keys.csv"}) {
        (void)peer.ask("use", Store::Systems, expanding(here(name)), "");
        used("in use by the desktop window", 0);
        (void)peer.ask("end-session", Store::Systems, "", "");
        dsd_managed_session_begin();
        CHECK(dsd_managed_use(expanding(here(name)).c_str()) == 1 && dsd_managed_session_narrow() == 0);
        used("in use by the terminal program", 1);
        dsd_managed_session_end();
    }
    /* Who names a file is said before a session is asked. */
    Fields profile_of = fields(profile("p", "p25"));
    profile_of[u"mappingCsvPath"] = dsd_library::text_json(path_text(here("b.csv")));
    const std::string profiles = text_at(store_file(Store::Profiles));
    put_text(store_file(Store::Profiles), "[" + object(profile_of) + "]");
    (void)peer.ask("use", Store::Systems, expanding(here("b.csv")), "");
    const Removed both = remove_agreed(&library, {"b.csv"});
    CHECK(both.status == Status::InUse && both.files.empty());
    CHECK(says(both.users, {"one groupCsvPath b.csv", "p mappingCsvPath b.csv stays"}));
    (void)peer.ask("end-session", Store::Systems, "", "");
    put_text(store_file(Store::Profiles), profiles);
    /* The thread that decodes changes nothing here, whoever uses what. */
    dsd_managed_session_begin();
    CHECK(dsd_managed_session_narrow() == 0);
    dsd_managed_session_running(1);
    CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Failed && is_whole("a.csv"));
    CHECK(library.users_of(entries({"a.csv"})).status == Status::Failed);
    CHECK(library.remove_left_records() == Status::Failed);
    dsd_managed_session_running(0);
    dsd_managed_session_end();
    /* One that has not said yet what it uses. */
    (void)peer.ask("begin-session", Store::Systems, "", "");
    CHECK(remove_agreed(&library, {"a.csv"}).status == Status::InUse && is_whole("a.csv"));
    (void)peer.ask("end-session", Store::Systems, "", "");
    CHECK(remove_agreed(&library, {"a.csv", "b.csv"}).status == Status::Ok && is_gone("a.csv") && is_gone("b.csv"));
    return 0;
}

/* Who names a file cannot be told of a store that is not whole. */
int
removed_damaged() {
    make_library();
    share();
    Library library(kPatientMs);
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        put_import("a.csv", "one", kSiteRecord);
        put_stores("", "", "");
        for (const char* const text : {"[1]", "{", ""}) {
            put_text(store_file(store), text);
            CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Lost && is_whole("a.csv"));
            CHECK(library.users_of(entries({"a.csv"})).status == Status::Lost);
            CHECK(text_at(store_file(store)) == text && staged() == 0);
        }
        /* Nor of one that is gone, nor once somebody saved over it. */
        CHECK(dsd_remove_file(store_file(store).c_str()) == 0);
        CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Lost && is_whole("a.csv"));
        CHECK(library.add(store, record(kMark, "", "{}")).status == Status::Ok && library.state(store) == State::Whole);
        CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Lost && is_whole("a.csv"));
        put_text(store_file(store), std::string(17U << 20, ' '));
        CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::CannotRead && is_whole("a.csv"));
    }
    /* The settings name none. */
    put_stores("", "", "");
    put_text(store_file(Store::Settings), "{");
    CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Ok && is_gone("a.csv"));
    CHECK(text_at(store_file(Store::Settings)) == "{");
    return 0;
}

/* Not shared, or without locks, or on the thread that decodes. */
int
removed_modes() {
    make_library();
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}), "", "");
    put_import("a.csv", "one", kSiteRecord);
    put_text(here("gone.csv") + ".rr", kSiteRecord);
    Library library(kPatientMs);
    const Entries unread(1);
    CHECK(library.remove_files(kMark, unread, {}).status == Status::NotShared);
    CHECK(library.users_of(unread).status == Status::NotShared);
    CHECK(library.remove_left_records() == Status::NotShared);
    library_folder_break_locks(1);
    share();
    CHECK(dsd_managed_current_mode() == DSD_MANAGED_NO_LOCKS);
    const std::vector<FileUser> users = users_now(&library, {"a.csv"});
    CHECK(says(users, {"one groupCsvPath a.csv"}));
    CHECK(library.remove_files(kMark, entries({"a.csv"}), users).status == Status::ReadOnly);
    CHECK(library.remove_left_records() == Status::ReadOnly);
    CHECK(is_whole("a.csv") && is_there(here("gone.csv") + ".rr") && !is_there(here(".staging")));
    CHECK(stored_value(Store::Systems, kSystem, "groupCsvPath") != "\"\"");
    return 0;
}

/* ---- Records that were left ---- */

int
removed_left() {
    make_library();
    share();
    Library library(kPatientMs);
    const auto put_left = [](const std::string& name) { put_text(here(name) + ".rr", kSiteRecord); };
    put_stores("", "", "");
    CHECK(library.remove_left_records() == Status::Ok && staged() == 0);
    /* A removal takes the records of its own files alone. */
    put_left("gone.csv");
    put_left("other.csv");
    put_import("a.csv", "one", kSiteRecord);
    Entries picked = entries({"a.csv"});
    put_text(here("a.csv"), "two");
    CHECK(library.remove_files(kMark, picked, {}).status == Status::FileChanged && is_there(here("gone.csv") + ".rr"));
    const Removed alone = library.remove_files(kMark, entries({"a.csv"}), {});
    CHECK(alone.status == Status::Ok && alone.files.empty() && is_gone("a.csv"));
    CHECK(is_there(here("gone.csv") + ".rr") && is_there(here("other.csv") + ".rr") && staged() == 0);
    put_import("b.csv", "one", kSiteRecord);
    CHECK(library.remove_left_records() == Status::Ok && is_gone("gone.csv") && is_gone("other.csv"));
    CHECK(is_whole("b.csv") && staged() == 0);
    /* Two that differ in the case of a letter, where they are two. */
    put_left("gone.csv");
    put_left("GONE.csv");
    CHECK(library.remove_left_records() == Status::Ok && library.remove_left_records() == Status::Ok);
    CHECK(is_gone("gone.csv") && is_gone("GONE.csv"));
    /* One that a session uses stays, and does not keep the others. */
    put_left("gone.csv");
    put_left("other.csv");
    dsd_managed_session_begin();
    CHECK(dsd_managed_use(expanding(here("gone.csv")).c_str()) == 1 && dsd_managed_session_narrow() == 0);
    CHECK(library.remove_left_records() == Status::Ok && is_there(here("gone.csv") + ".rr") && is_gone("other.csv"));
    dsd_managed_session_end();
    /* An import that comes to its place meanwhile. */
    (void)change_while(
        [&]() {
            CHECK(library.remove_left_records() == Status::Ok);
            return Saved();
        },
        [&]() { put_import("gone.csv", "new", kSiteRecord); });
    CHECK(is_whole("gone.csv") && staged() == 0);
    return 0;
}

/* Who names a file that is gone needs its record: it says whether a site ends with the file. */
int
removed_left_named() {
    make_library();
    share();
    Library library(kPatientMs);
    const auto is_left = [](const char* name) { return is_there(here(name) + ".rr"); };
    const auto put_left = [&](const std::string& systems, const std::string& lists, const std::string& profiles) {
        put_text(here("gone.csv") + ".rr", kSiteRecord);
        put_text(here("other.csv") + ".rr", kSiteRecord);
        put_stores(systems, lists, profiles);
    };
    Fields holder = fields(profile("p", "p25"));
    holder[u"mappingCsvPath"] = dsd_library::text_json(path_text(here("gone.csv")));
    const std::string system = system_naming({{u"groupCsvPath", "gone.csv"}}, kSite);
    const std::string profiles[] = {"", object(holder)};
    for (const std::string& held : profiles) {
        put_left(held.empty() ? system : "", "", held);
        CHECK(library.remove_left_records() == Status::Ok && is_left("gone.csv") && is_gone("other.csv"));
        put_import("a.csv", "one", kSiteRecord);
        CHECK(library.remove_files(kMark, entries({"a.csv"}), {}).status == Status::Ok && is_left("gone.csv"));
    }
    /* Through a list that is there. */
    put_import("targets.csv", std::string(kTargets) + "a,p25-trunk,450000000,gone.csv,250,2000,x\n", kTargetsRecord);
    put_left("", list_naming({{u"targetsCsvPath", "targets.csv"}}), "");
    CHECK(library.remove_left_records() == Status::Ok && is_left("gone.csv") && is_gone("other.csv"));
    /* Nobody can tell which file is named. */
    put_left(system_naming({{u"groupCsvPath", "/" + std::string(5000, 'a')}}), "", "");
    CHECK(library.remove_left_records() == Status::InUse && is_left("gone.csv") && is_left("other.csv"));
    /* Nor who names what, in a store that is damaged or in a library that is not there. */
    put_left("", "", "");
    put_text(store_file(Store::ScanLists), "[1]");
    CHECK(library.remove_left_records() == Status::Lost && is_left("gone.csv") && is_left("other.csv"));
    put_stores("", "", "");
    /* Another program saves over a store that was lost, or puts one there in which ids are lost, after it was asked and
       before the lock is had. */
    const std::string one = std::string(R"({"uid":")") + kSystem + R"("})";
    const std::string twice = "[" + one + "," + one + "]";
    for (const bool is_noted : {true, false}) {
        bool is_asked = false;
        const Steps steps([&is_asked, &twice, is_noted](FileStep step, int /*number*/) {
            if (step == FileStep::Lock && !is_asked) {
                is_asked = true;
                put_text(is_noted ? loss_note_file() : store_file(Store::Systems),
                         is_noted ? R"({"id":"1","lost":[{"id":"2","store":"systems","why":"gone"}]})" : twice);
            }
            return StepFate::Go;
        });
        CHECK(library.remove_left_records() == Status::Lost && is_asked);
        CHECK(is_left("gone.csv") && is_left("other.csv"));
        put_stores("", "", "");
    }
    put_stores("", "", "");
    CHECK(dsd_remove_file(at(std::string("library") + kSeparator + "mark").c_str()) == 0);
    CHECK(library.remove_left_records() != Status::Ok && is_left("gone.csv") && is_left("other.csv"));
    return 0;
}

/* Two that are gone and differ in the case of a letter: which is meant nobody can tell, on a system where they are one
   file or on one where they are two. */
int
removed_left_twins() {
    make_library();
    share();
    Library library(kPatientMs);
    put_text(here("A.csv") + ".rr", kSiteRecord);
    if (is_there(here("a.csv") + ".rr")) {
        return 0; /* they are one */
    }
    put_text(here("a.csv") + ".rr", kOwnRecord);
    const std::string system = system_naming({{u"groupCsvPath", "a.csv"}}, kSite);
    put_stores(system, "", "");
    const Entries both = entries({"A.csv", "a.csv"});
    const Removed asked = library.users_of(both);
    CHECK(asked.status == Status::Ok && says(asked.users, {"one groupCsvPath  stays"}));
    CHECK(library.remove_files(kMark, both, asked.users).status == Status::InUse);
    CHECK(library.remove_left_records() == Status::Ok && is_stored(Store::Systems, kSystem, system));
    CHECK(is_there(here("a.csv") + ".rr"));
    /* Asked for alone it is that one, whose record says that the list was the user's own. */
    const Entries one = entries({"a.csv"});
    CHECK(library.remove_files(kMark, one, library.users_of(one).users).status == Status::Ok && is_gone("a.csv"));
    CHECK(is_stored(Store::Systems, kSystem, system_naming({{u"groupCsvPath", ""}}, kSite)));
    /* One that is there is not meant by the name of the other, which is gone without a record. */
    put_import("A.csv", "one", kSiteRecord);
    put_stores(system, "", "");
    const Entries mixed = entries({"A.csv", "a.csv"});
    const Removed told = library.users_of(mixed);
    CHECK(says(told.users, {"one groupCsvPath a.csv site"}));
    CHECK(library.remove_files(kMark, mixed, told.users).status == Status::Ok && is_gone("A.csv"));
    return 0;
}

/* One whose bundle is there stays, whoever names what; to remove it as an import takes both. */
int
removed_left_bundles() {
    make_library();
    share();
    Library library(kPatientMs);
    put_stores("", "", "");
    for (const char* const name : {"a.csv", "bundles/b1/a.csv"}) {
        put_bundle();
        put_text(here(name) + ".rr", kBundleRecord);
        put_text(here("gone.csv") + ".rr", kSiteRecord);
        CHECK(library.remove_left_records() == Status::Ok && is_gone("gone.csv") && staged() == 0);
        CHECK(is_there(here(name) + ".rr") && is_there(here("bundles/b1/keys.csv")));
        CHECK(library.remove_files(kMark, entries({name}), {}).status == Status::Ok && is_gone(name));
        CHECK(!is_there(here("bundles/b1")));
    }
    /* Without the folder it is a record like the others. */
    put_text(here("a.csv") + ".rr", kBundleRecord);
    put_text(here("b.csv") + ".rr", kBundleRecord);
    CHECK(library.remove_left_records() == Status::Ok && is_gone("a.csv") && is_gone("b.csv"));
    /* The folder that comes meanwhile keeps it. */
    put_text(here("a.csv") + ".rr", kBundleRecord);
    put_text(here("gone.csv") + ".rr", kSiteRecord);
    (void)change_while(
        [&]() {
            CHECK(library.remove_left_records() == Status::Ok);
            return Saved();
        },
        put_bundle);
    CHECK(is_there(here("a.csv") + ".rr") && is_gone("gone.csv"));
    return 0;
}

/* More than are taken with one hold of the lock: the rest goes the next time. */
int
removed_left_many() {
    constexpr int kMany = 260;
    make_library();
    share();
    Library library(kPatientMs);
    const auto path = [](int i) { return here("left-" + std::to_string(i) + ".csv.rr"); };
    for (int i = 0; i < kMany; ++i) {
        std::FILE* const fp = dsd_fopen_private(path(i).c_str(), "wb");
        CHECK(fp != nullptr && std::fputs(kSiteRecord, fp) >= 0 && std::fclose(fp) == 0);
    }
    const auto left = [&]() {
        int count = 0;
        for (int i = 0; i < kMany; ++i) {
            count += is_there(path(i)) ? 1 : 0;
        }
        return count;
    };
    CHECK(library.remove_left_records() == Status::Ok && left() == kMany - 256);
    CHECK(library.remove_left_records() == Status::Ok && left() == 0);
    /* Those that somebody names do not count: the last one would be kept by them for ever. */
    std::string systems;
    for (int i = 0; i < kMany; ++i) {
        put_text(path(i), kSiteRecord);
        systems += (i == 0 ? "" : ",")
                   + system_naming({{u"groupCsvPath", "left-" + std::to_string(i) + ".csv"}}, "",
                                   ("0a0b0c0d-0000-4000-8000-000000000" + std::to_string(100 + i)).c_str());
    }
    put_stores(systems, "", "");
    put_text(here("z.csv") + ".rr", kSiteRecord);
    CHECK(library.remove_left_records() == Status::Ok && is_gone("z.csv") && left() == kMany);
    return 0;
}

/* ---- The other program at the same time ---- */

int
removed_races() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const std::string name_it = object(naming(u"groupCsvPath", here("a.csv")));
    const auto fresh = [&]() {
        put_import("a.csv", "one", kSiteRecord);
        put_stores(system_with(""), "", "");
        CHECK(library.load() == Status::Ok);
        return entries({"a.csv"});
    };
    const auto remove_while = [&](const Entries& picked, const std::vector<FileUser>& agreed,
                                  const std::function<void()>& meanwhile) {
        Removed removed;
        (void)change_while(
            [&]() {
                removed = library.remove_files(kMark, picked, agreed);
                return Saved();
            },
            meanwhile);
        return removed;
    };
    /* A save that names it: nobody was asked about that one, then it is agreed to. */
    Entries picked = fresh();
    const auto save_it = [&]() { CHECK(peer.ask("name-file", Store::Systems, kSystem, name_it) == Status::Ok); };
    Removed removed = remove_while(picked, {}, save_it);
    CHECK(removed.status == Status::InUse && says(removed.users, {"one groupCsvPath a.csv"}) && is_whole("a.csv"));
    CHECK(library.remove_files(kMark, picked, removed.users).status == Status::Ok && is_gone("a.csv"));
    CHECK(stored_value(Store::Systems, kSystem, "groupCsvPath") == "\"\"");
    /* The removal first: the save finds another file, or none. */
    picked = fresh();
    CHECK(library.remove_files(kMark, picked, {}).status == Status::Ok);
    CHECK(peer.ask("name-file", Store::Systems, kSystem, name_it) == Status::FileChanged);
    CHECK(stored_value(Store::Systems, kSystem, "groupCsvPath").empty());
    /* A start that takes it. */
    picked = fresh();
    removed = remove_while(picked, {}, [&]() { (void)peer.ask("use", Store::Systems, expanding(here("a.csv")), ""); });
    CHECK(removed.status == Status::InUse && is_about(removed, "a.csv") && is_whole("a.csv"));
    (void)peer.ask("end-session", Store::Systems, "", "");
    CHECK(library.remove_files(kMark, picked, {}).status == Status::Ok && is_gone("a.csv"));
    CHECK(peer.ask("open", Store::Systems, expanding(here("a.csv")), "") == Status::FileChanged);
    /* An import over it. */
    picked = fresh();
    removed = remove_while(picked, {}, [&]() { CHECK(peer.ask("import", Store::Systems, "a.csv", "") == Status::Ok); });
    CHECK(removed.status == Status::FileChanged && text_at(here("a.csv")) == "imported" && is_whole("a.csv"));
    picked = fresh();
    CHECK(library.remove_files(kMark, picked, {}).status == Status::Ok && is_gone("a.csv"));
    CHECK(peer.ask("import", Store::Systems, "a.csv", "") == Status::Ok && is_whole("a.csv"));
    CHECK(library.remove_files(kMark, picked, {}).status == Status::FileChanged && is_whole("a.csv"));
    /* A removal of the same file. */
    picked = fresh();
    removed =
        remove_while(picked, {}, [&]() { CHECK(peer.ask("remove-files", Store::Systems, "a.csv", "") == Status::Ok); });
    CHECK(removed.status == Status::FileChanged && is_gone("a.csv"));
    /* The lock is not let go of. */
    picked = fresh();
    peer.hold_lock();
    Library hasty(0);
    CHECK(hasty.remove_files(kMark, picked, {}).status == Status::Busy && is_whole("a.csv"));
    CHECK(hasty.remove_left_records() == Status::Busy);
    peer.let_go();
    return 0;
}

/* ---- Every step stopped, and every step failing ---- */

int
removed_stops() {
    make_library();
    int number = 0;
    int stopped = 0;
    do {
        put_going();
        stopped = run_part("remove-until", std::to_string(number++));
        CHECK(stopped == 0 || stopped == kStopped);
        check_nothing_dangles();
        library_folder_await_slots();
        CHECK(run_part("remove-again", "") == 0);
        library_folder_await_slots();
        check_all_gone();
    } while (stopped != 0);
    CHECK(number > 12);
    return 0;
}

int
removed_failures() {
    make_library();
    share();
    int refused = 0;
    int let_go = 0;
    int left_alone = 0;
    for (const StepFate fate : {StepFate::Fail, StepFate::DoneButFails}) {
        int count = 0;
        for (int number = 0; number <= count; ++number) {
            put_going();
            Library library(kPatientMs);
            const std::vector<FileUser> users = users_now(&library, going());
            const Entries files = entries(going());
            Removed removed;
            {
                const AllSteps steps(
                    [number, fate](int at, bool /*changes*/) { return at == number ? fate : StepFate::Go; });
                removed = library.remove_files(kMark, files, users);
                count = AllSteps::count();
            }
            check_nothing_dangles();
            CHECK(files_named(".tmp.") == 0 && removed.left.count == 0);
            const Names naming = still_naming();
            if (removed.status == Status::Ok) {
                /* A record alone can have stayed, and is said to be there; nobody names it, so it goes as one that was
                   left. */
                for (const std::string& path : removed.files) {
                    CHECK(!is_there(path) && is_there(path + ".rr"));
                    left_alone += 1;
                }
                CHECK(library.remove_left_records() == Status::Ok);
                check_all_gone();
            } else if (removed.status == Status::CannotRead) {
                CHECK(are_as_put() && naming == said(users) && removed.users.empty() && removed.files.empty());
                CHECK(remove_agreed(&library, going()).status == Status::Ok);
            } else {
                /* All files came back, and the answer has who still names them; with that alone it is finished. */
                CHECK(removed.status == Status::Failed && are_as_put());
                CHECK(said(removed.users) == naming && removed.files == paths_of(going()));
                CHECK(removed.let_go == (naming.size() < users.size()));
                refused += 1;
                let_go += removed.let_go ? 1 : 0;
                CHECK(library.remove_files(kMark, left_by(removed), removed.users).status == Status::Ok);
            }
            check_all_gone();
            (void)dsd_remove_tree(here(".staging").c_str()); /* the step that failed can be that */
        }
        CHECK(count > 25);
    }
    CHECK(refused > 10 && let_go > 3 && left_alone > 0);
    /* What cannot be brought back is named, with the folder that has it, and what is left goes the next time. */
    put_going();
    Library library(kPatientMs);
    const std::vector<FileUser> users = users_now(&library, going());
    g_moves = 0;
    dsd_app_import_change_steps_for_test(no_way_back);
    const Removed removed = library.remove_files(kMark, entries(going()), users);
    dsd_app_import_change_steps_for_test(nullptr);
    CHECK(removed.status == Status::Failed && removed.let_go && removed.users.empty());
    CHECK(removed.files.size() == 3 && !is_there(here("map.csv")) && is_whole("group.csv") && is_whole("targets.csv"));
    CHECK(removed.left.count == 1 && leaf(removed.left.path) == "map.csv" && is_there(removed.left.kept));
    check_nothing_dangles();
    CHECK(library.remove_files(kMark, left_by(removed), removed.users).status == Status::Ok);
    check_all_gone();
    /* One inside a bundle is told by its whole path. All waits of a removal that fails end together. */
    put_bundle();
    put_import("bundles/b1/a.csv", kMap, kBundleRecord);
    put_stores(system_naming({{u"chanCsvPath", "bundles/b1/a.csv"}}), "", "");
    g_moves = 1;
    dsd_app_import_change_steps_for_test(no_way_back);
    const Removed inside = remove_agreed(&library, {"bundles/b1/a.csv"});
    dsd_app_import_change_steps_for_test(nullptr);
    CHECK(inside.status == Status::Failed && inside.let_go && is_about(inside, "bundles/b1/a.csv"));
    CHECK(library.remove_files(kMark, left_by(inside), inside.users).status == Status::Ok);
    CHECK(!is_there(here("bundles/b1")));
    put_import("a.csv", "one", kSiteRecord);
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}), "", "");
    const std::vector<FileUser> namers = users_now(&library, {"a.csv"});
    library_folder_forget_waits();
    {
        const Steps steps([](FileStep step, int /*number*/) {
            errno = EIO;
            return step == FileStep::Replace ? StepFate::Fail : StepFate::Go;
        });
        CHECK(library.remove_files(kMark, entries({"a.csv"}), namers).status == Status::Failed);
    }
    CHECK(library_folder_waited_once() != 0 && is_whole("a.csv"));
    return 0;
}

/* A store of which nobody can say whether it was put in place, and one that fails when the first one is. */
int
removed_uncertain() {
    make_library();
    share();
    Library library(kPatientMs);
    for (const bool readable : {true, false}) {
        put_going();
        const std::vector<FileUser> users = users_now(&library, going());
        const Entries files = entries(going());
        Removed removed;
        {
            int reads = -1;
            const Steps steps([&reads, readable](FileStep step, int /*number*/) {
                errno = EIO;
                if (step == FileStep::Replace) {
                    reads = 0;
                    return StepFate::DoneButFails;
                }
                reads += step == FileStep::Read && reads >= 0 ? 1 : 0;
                const bool fails = step == FileStep::Read && (readable ? reads == 1 : reads > 0);
                return fails ? StepFate::Fail : StepFate::Go;
            });
            removed = library.remove_files(kMark, files, users);
        }
        CHECK(removed.status == Status::MaybeSaved && removed.let_go && removed.files == paths_of(going()));
        /* The systems were put in place. Who cannot be read again is still said to name them. */
        CHECK(still_naming().size() == 2 && are_as_put());
        CHECK(said(removed.users) == (readable ? still_naming() : said(users)));
        CHECK(library.load() == Status::Ok);
        CHECK(library.remove_files(kMark, left_by(removed), removed.users).status == Status::Ok);
        check_all_gone();
    }
    /* Of one that is not there at all it is enough that somebody still names it. */
    put_stores(system_naming({{u"groupCsvPath", "a.csv"}}), list_naming({{u"groupCsvPath", "a.csv"}}), "");
    Removed removed;
    {
        int replaced = 0;
        const Steps steps([&replaced](FileStep step, int /*number*/) {
            replaced += step == FileStep::Replace ? 1 : 0;
            errno = EIO;
            return step == FileStep::Replace && replaced == 2 ? StepFate::Fail : StepFate::Go;
        });
        removed = remove_agreed(&library, {"a.csv"});
    }
    CHECK(removed.status == Status::Failed && removed.let_go && says(removed.users, {"list groupCsvPath a.csv"}));
    CHECK(is_about(removed, "a.csv"));
    CHECK(library.remove_files(kMark, left_by(removed), removed.users).status == Status::Ok);
    CHECK(stored_value(Store::ScanLists, "list", "groupCsvPath") == "\"\"");
    return 0;
}

/* How long the lock is held: said, not judged. 200 files that 1,000 systems name with DSD_NEO_TEST_TIMES set. */
int
removed_times() {
    const bool all = std::getenv("DSD_NEO_TEST_TIMES") != nullptr;
    const int files = all ? 200 : 20;
    const int systems = all ? 1000 : 100;
    make_library();
    share();
    Library library(kPatientMs);
    Names names;
    std::string records;
    for (int i = 0; i < files; ++i) {
        names.push_back("time-" + std::to_string(i) + ".csv");
        put_import(names.back(), i == 0 ? "one" : kMap, i == 0 ? kSiteRecord : kMapRecord);
    }
    put_import("stays.csv", kMap, kMapRecord);
    for (int i = 0; i < systems; ++i) {
        const std::string number = std::to_string(1000 + i);
        const std::string uid = "0a0b0c0d-0000-4000-8000-00000000" + number;
        records += (i == 0 ? "" : ",")
                   + system_naming({{u"groupCsvPath", names[0]}, {u"chanCsvPath", i < files ? names[i] : "stays.csv"}},
                                   std::string(kSite) + R"(,"name":"site )" + number + "\"", uid.c_str());
    }
    put_stores(records, "", "");
    CHECK(library.load() == Status::Ok);
    const Entries picked = entries(names);
    const std::uint64_t asked = dsd_realtime_mono_ns();
    const std::vector<FileUser> users = library.users_of(picked).users;
    CHECK(users.size() == static_cast<std::size_t>(systems + files));
    const std::uint64_t start = dsd_realtime_mono_ns();
    const int holds = library_folder_holds();
    std::uint64_t locked = 0;
    std::uint64_t moved = 0;
    {
        const Steps steps([&](FileStep step, int /*number*/) {
            locked = step == FileStep::Locked ? dsd_realtime_mono_ns() : locked;
            moved = step == FileStep::Remove ? dsd_realtime_mono_ns() : moved;
            return StepFate::Go;
        });
        CHECK(library.remove_files(kMark, picked, users).status == Status::Ok);
    }
    const std::uint64_t end = dsd_realtime_mono_ns();
    CHECK(library_folder_holds() == holds + 1 && locked != 0 && moved != 0);
    const double held = static_cast<double>(library_folder_held_ns()) / 1e6; /* nothing is left: it was taken once */
    const auto ms = [](std::uint64_t from, std::uint64_t to) { return static_cast<double>(to - from) / 1e6; };
    DSD_FPRINTF(
        stderr,
        "%d files, %d systems: asked in %.1f ms; removed in %.1f ms, of which %.1f ms before the lock; that was "
        "held for %.1f ms, the first %.1f until the files went\n",
        files, systems, ms(asked, start), ms(start, end), ms(start, locked), held, ms(locked, moved));
    CHECK(std::all_of(names.begin(), names.end(), is_gone) && is_whole("stays.csv"));
    return 0;
}

/* ---- Names that are taken ---- */

int
names_handed() {
    make_library();
    share();
    Library library(kPatientMs);
    Fields named = fields(profile("p", "p25"));
    named[u"vendorCsvPath"] = dsd_library::text_json(path_text(here("vendor.csv")));
    put_stores(system_naming({{u"chanCsvPath", "chan.csv"}, {u"groupCsvPath", "/elsewhere/free.csv"}}),
               list_naming({{u"targetsCsvPath", "targets.csv"}}), object(named));
    CHECK(library.load() == Status::Ok);
    dsd_app_import_names* names = nullptr;
    const auto given = [&names](const char* wanted) {
        char path[DSD_APP_IMPORT_PATH_MAX];
        CHECK(dsd_app_import_names_file(names, wanted, 0, path) == 0);
        return leaf(path);
    };
    CHECK(dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_READ);
    CHECK(library.add_names(names) == Status::Ok);
    CHECK(given("chan.csv") == "chan (2).csv" && given("TARGETS.csv") == "TARGETS (2).csv");
    CHECK(given("vendor.csv") == "vendor (2).csv" && given("free.csv") == "free.csv");
    dsd_app_import_names_free(names);
    /* What could be read of a damaged store is handed over, and it is said that there may be more. */
    put_text(store_file(Store::Systems), "[" + system_naming({{u"chanCsvPath", "chan.csv"}}) + ",1]");
    CHECK(library.load() == Status::Ok && dsd_app_import_names_read(&names) == DSD_APP_IMPORTS_READ);
    CHECK(library.add_names(names) == Status::CannotRead && given("chan.csv") == "chan (2).csv");
    dsd_app_import_names_free(names);
    return 0;
}

/* ---- The other program ---- */

int
removal_part(const std::string& name, const std::string& word) {
    return name == "remove-until" ? remove_until(word) : name == "remove-again" ? remove_again(word) : -1;
}

/* "open" is a session that opens a file, FileChanged when it is not there; "remove-files" removes an import, which
   whoever names it has agreed to; "import" puts one there. */
bool
obey_removal(Library* library, const std::vector<std::string>& order, Status* answer) {
    if (order[0] == "remove-files") {
        *answer = remove_agreed(library, Names(1, order[2])).status;
    } else if (order[0] == "open") {
        dsd_managed_session_begin();
        CHECK(dsd_managed_use(order[2].c_str()) == 1);
        std::FILE* const fp = dsd_path_fopen_user_read_file(order[2].c_str(), nullptr, 0);
        *answer = fp != nullptr ? Status::Ok : Status::FileChanged;
        if (fp != nullptr) {
            (void)std::fclose(fp);
        }
        dsd_managed_session_end();
    } else if (order[0] == "import") {
        const dsd_app_import_entry there = entries(Names(1, order[2]))[0];
        dsd_app_import_change* const change = dsd_app_import_change_new();
        dsd_import_record record = {};
        DSD_SNPRINTF(record.rr.kind, sizeof record.rr.kind, "group");
        record.rr.sid = 7;
        const dsd_app_import_wanted wanted = {"imported", 8, &record, nullptr};
        const bool nothing = there.state == DSD_APP_IMPORT_NO_RECORD;
        CHECK(change != nullptr);
        CHECK(dsd_app_import_put_record(change, there.path, nothing ? nullptr : &there, &wanted)
              == DSD_APP_IMPORT_CHANGE_DONE);
        *answer = dsd_app_import_commit(change, nullptr) == DSD_APP_IMPORT_CHANGE_DONE ? Status::Ok : Status::Failed;
        dsd_app_import_change_free(change);
    } else {
        return false;
    }
    return true;
}

/* ---- Key files ---- */

namespace {

const char* const kKeyFiles[] = {"p/0a0b0c0d-0000-4000-8000-000000000001.hex.csv",
                                 "p/0a0b0c0d-0000-4000-8000-000000000002.dec.csv",
                                 "p/0a0b0c0d-0000-4000-8000-000000000003.map.csv",
                                 /* One that was being written. */
                                 "p/0a0b0c0d-0000-4000-8000-000000000004.hex.csv.a1B2c3",
                                 /* These were not made there. */
                                 "p/0a0b0c0d-0000-4000-8000-000000000005.hex.csv.bak", "p/mine.csv",
                                 "q/0a0b0c0d-0000-4000-8000-000000000007.hex.csv",
                                 /* No id is made like that. */
                                 "p/00000000-0000-0000-0000-000000000000.hex.csv"};

std::string
key_file(int number) {
    return at("library/decryption/") + kKeyFiles[number - 1];
}

/* The name alone of a key file, as if it were in a folder that is not there any more. */
std::string
moved_key_file(int number) {
    return in_temporary("before/") + kKeyFiles[number - 1];
}

void
put_key_files() {
    for (const char* const folder : {"library/decryption", "library/decryption/p", "library/decryption/q"}) {
        CHECK(dsd_mkdir(at(folder).c_str(), 0700) == 0 || is_there(at(folder)));
    }
    for (int number = 1; number <= 8; ++number) {
        put_text(key_file(number), "1,2\n");
    }
}

/* The numbers of those that are there. */
std::string
key_files_left() {
    std::string out;
    for (int number = 1; number <= 8; ++number) {
        out += is_there(key_file(number)) ? std::to_string(number) : "";
    }
    return out;
}

/* The member @p key with @p path, as a record has it. */
std::string
path_member(const char* key, const std::string& path) {
    const dsd_library::Json text = dsd_library::text_json(path_text(path));
    return "\"" + std::string(key) + "\":" + std::string(text.begin(), text.end());
}

/* The target list @p name, an import or a file of the user's own, whose target has the key file @p keys. */
std::string
targets_with(const std::string& keys) {
    return "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes,keys_hex_csv\n"
           "x,p25-conventional,851000000,,,,,"
           + keys + "\n";
}

/* Every way in which a record mentions a key file: what it has there is not where the file is. */
void
check_mentioned(const std::function<std::string()>& remaining) {
    std::string upper = kKeyFiles[0];
    std::transform(upper.begin(), upper.end(), upper.begin(),
                   [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
    put_stores(system_with(path_member("keyCsvPath", "library\\decryption\\" + upper)), "", "");
    CHECK(remaining().find('1') != std::string::npos);
    put_stores("", "", R"({"uid":"borrower",)" + path_member("legacyCsvPath", moved_key_file(1)) + "}");
    CHECK(remaining().find('1') != std::string::npos);
    put_import("t.csv", targets_with(moved_key_file(1)), kTargetsRecord);
    put_stores("", list_naming({{u"targetsCsvPath", "t.csv"}}), "");
    CHECK(remaining().find('1') != std::string::npos);
    const std::string own = in_temporary("own.csv");
    put_text(own, targets_with(moved_key_file(1)));
    put_stores("", list_naming({{u"targetsCsvPath", own}}), "");
    CHECK(remaining().find('1') != std::string::npos);
    CHECK(dsd_remove_file(own.c_str()) == 0);
}

} // namespace

/* The key files of a profile that is gone: those that were made for it, and that no record mentions. */
int
removed_made() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::string profile_p = R"({"uid":"p",)" + path_member("legacyCsvPath", key_file(6)) + R"(,"compiled":{)"
                                  + path_member("keysHexCsvPath", key_file(1)) + ","
                                  + path_member("keysDecCsvPath", key_file(2)) + ","
                                  + path_member("dmrTgKeyCsvPath", key_file(6)) + "}}";
    const auto remove = [&](const std::string& mark) {
        put_key_files();
        CHECK(library.load() == Status::Ok);
        return library.remove_made_files(record(mark, "p", profile_p)).status;
    };
    put_stores("", "", "");
    CHECK(remove(kMark) == Status::Ok && key_files_left() == "345678");
    check_mentioned([&]() {
        CHECK(remove(kMark) == Status::Ok);
        return key_files_left();
    });
    CHECK(remove(kOtherMark) == Status::OtherLibrary && key_files_left() == "12345678");
    CHECK(library.remove_made_files(record(kMark, "../decryption/p", profile_p)).status == Status::Ok);
    CHECK(key_files_left() == "12345678");

    /* While nobody can tell who mentions them. */
    put_import("t.csv", "no targets", kTargetsRecord);
    put_stores("", list_naming({{u"targetsCsvPath", "t.csv"}}), "");
    CHECK(remove(kMark) == Status::CannotRead && key_files_left() == "12345678");
    put_text(store_file(Store::ScanLists), "{");
    CHECK(remove(kMark) == Status::Lost && key_files_left() == "12345678");
    put_stores("", "", "");
    put_text(store_file(Store::Settings), "{");
    CHECK(remove(kMark) == Status::Lost && key_files_left() == "12345678");
    put_text(store_file(Store::Settings), "{}");
    put_stores("", "", "");
    CHECK(dsd_managed_session_begin() == DSD_MANAGED_OK);
    CHECK(remove(kMark) == Status::InUse && key_files_left() == "12345678");
    dsd_managed_session_end();

    /* A record of this library, which is read again meanwhile. */
    put_stores("", "", profile_p);
    put_key_files();
    CHECK(library.load() == Status::Ok);
    const Row& shown = library.rows(Store::Profiles).front();
    Library other(kPatientMs);
    CHECK(other.remove(Store::Profiles, Row(shown)).status == Status::Ok);
    CHECK(library.remove_made_files(shown).status == Status::Ok && key_files_left() == "345678");
    CHECK(dsd_remove_tree(at("library/decryption").c_str()) == 0);
    return 0;
}

/* Key files that no record mentions: of earlier saves, and of a program that ended before it saved. */
int
removed_key_files() {
    static int said = 0;
    dsd_neo_log_set_tap([](dsd_neo_log_level_t /*level*/, const char* text,
                           void* /*ctx*/) { said += std::strstr(text, "key files stay") != nullptr ? 1 : 0; },
                        nullptr);
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto sweep = [&]() {
        put_key_files();
        return library.remove_left_key_files().status;
    };
    put_stores("", "", "");
    CHECK(library.remove_left_key_files().status == Status::Ok);    /* there is none */
    CHECK(sweep() == Status::Ok && key_files_left() == "12345678"); /* somebody may be about to save */
    library_folder_later(3600); /* which is less than that for a file of a moment ago, unless the second is over */
    const std::int64_t began = std::int64_t{dsd_realtime_time()};
    CHECK(sweep() == Status::Ok && (key_files_left() == "12345678" || std::int64_t{dsd_realtime_time()} != began));
    library_folder_later(3700);
    CHECK(sweep() == Status::Ok && key_files_left() == "568");
    CHECK(is_there(at("library/decryption/q"))); /* somebody may be about to write there */
    check_mentioned([&]() {
        CHECK(sweep() == Status::Ok);
        return key_files_left();
    });

    /* Another program has the library, or something was lost, or cannot be read, or a session uses them. */
    put_stores("", "", "");
    peer.hold_lock();
    Library hurried(1);
    CHECK(said == 0);
    CHECK(hurried.remove_left_key_files().status == Status::Busy && said == 1);
    peer.let_go();
    const std::pair<Store, const char*> stores[] = {
        {Store::Systems, "[]"}, {Store::ScanLists, "[]"}, {Store::Profiles, "[]"}, {Store::Settings, "{}"}};
    for (const auto& store : stores) {
        put_text(store_file(store.first), "{");
        CHECK(sweep() == Status::Lost && key_files_left() == "12345678");
        put_text(store_file(store.first), store.second);
    }
    put_import("t.csv", "no targets", kTargetsRecord);
    put_stores("", list_naming({{u"targetsCsvPath", "t.csv"}}), "");
    CHECK(sweep() == Status::CannotRead && key_files_left() == "12345678");
    put_stores("", "", "");
    CHECK(dsd_managed_session_begin() == DSD_MANAGED_OK);
    CHECK(sweep() == Status::InUse && key_files_left() == "12345678");
    dsd_managed_session_end();

    /* What they are right before they go counts. */
    {
        const Steps steps([](FileStep step, int /*number*/) {
            if (step == FileStep::Lock) {
                library_folder_later(0); /* as if they had just been written anew */
            }
            return StepFate::Go;
        });
        CHECK(sweep() == Status::Ok && key_files_left() == "12345678");
    }
    library_folder_later(3700);
#ifndef _WIN32
    {
        bool is_moved = false;
        const Steps steps([&is_moved](FileStep step, int /*number*/) {
            if (step == FileStep::Lock && !is_moved) {
                is_moved = true;
                const std::string folder = at("library/decryption/q");
                const std::string moved = in_temporary("moved");
                CHECK(std::rename(folder.c_str(), moved.c_str()) == 0 && symlink(moved.c_str(), folder.c_str()) == 0);
            }
            return StepFate::Go;
        });
        CHECK(sweep() == Status::Ok && key_files_left() == "5678");
    }
    CHECK(sweep() == Status::Ok && key_files_left() == "5678"); /* nor is a link gone into */
    CHECK(unlink(at("library/decryption/q").c_str()) == 0 && dsd_remove_tree(in_temporary("moved").c_str()) == 0);

    /* The library itself is moved, and a link is in its place. */
    {
        bool is_moved = false;
        const Steps steps([&is_moved](FileStep step, int /*number*/) {
            if (step == FileStep::Lock && !is_moved) {
                is_moved = true;
                const std::string moved = at("library.moved");
                CHECK(std::rename(at("library").c_str(), moved.c_str()) == 0
                      && symlink(moved.c_str(), at("library").c_str()) == 0);
            }
            return StepFate::Go;
        });
        (void)sweep();
        CHECK(key_files_left() == "12345678");
    }
    CHECK(unlink(at("library").c_str()) == 0 && std::rename(at("library.moved").c_str(), at("library").c_str()) == 0);

    /* A channel map is at a path that leads to another one by the time that the lock is there. */
    for (const char* const folder : {"maps1", "maps2"}) {
        CHECK(dsd_mkdir(in_temporary(folder).c_str(), 0700) == 0);
    }
    const std::string link = in_temporary("current");
    put_text(in_temporary("maps1/t.csv"), targets_with(""));
    put_text(in_temporary("maps2/t.csv"), targets_with(moved_key_file(1)));
    CHECK(symlink(in_temporary("maps1").c_str(), link.c_str()) == 0);
    put_stores("", list_naming({{u"targetsCsvPath", link + "/t.csv"}}), "");
    CHECK(library.load() == Status::Ok);
    {
        bool is_moved = false;
        const Steps steps([&is_moved, &link](FileStep step, int /*number*/) {
            if (step == FileStep::Lock && !is_moved) {
                is_moved = true;
                CHECK(unlink(link.c_str()) == 0 && symlink(in_temporary("maps2").c_str(), link.c_str()) == 0);
            }
            return StepFate::Go;
        });
        CHECK(sweep() == Status::Busy && key_files_left() == "12345678");
    }
    CHECK(unlink(link.c_str()) == 0 && dsd_remove_tree(in_temporary("maps1").c_str()) == 0
          && dsd_remove_tree(in_temporary("maps2").c_str()) == 0);
    put_stores("", "", "");

    /* The end of this name is that of a key file, and a backslash is part of it here. */
    const std::string notes = at("library/decryption/p/notes\\0a0b0c0d-0000-4000-8000-000000000001.hex.csv");
    put_text(notes, "mine");
    CHECK(sweep() == Status::Ok && is_there(notes));

    /* One folder cannot be looked into, or not at what is in it: the others are, and it is not done. */
    const std::string folder = at("library/decryption/p");
    for (const mode_t rights : {mode_t{0}, mode_t{0400}}) {
        put_key_files();
        CHECK(chmod(folder.c_str(), rights) == 0);
        if (access(key_file(1).c_str(), F_OK) != 0) { /* root can */
            CHECK(library.remove_left_key_files().status == Status::CannotRead);
        }
        CHECK(chmod(folder.c_str(), 0700) == 0 && !is_there(key_file(7)));
    }
    /* Nor can what is in the folder with the folders. */
    put_key_files();
    CHECK(chmod(at("library/decryption").c_str(), 0400) == 0);
    if (access(folder.c_str(), F_OK) != 0) {
        CHECK(library.remove_left_key_files().status == Status::CannotRead);
    }
    CHECK(chmod(at("library/decryption").c_str(), 0700) == 0);
#endif
    CHECK(dsd_remove_tree(at("library/decryption").c_str()) == 0);
    dsd_neo_log_set_tap(nullptr, nullptr);
    CHECK(said == 1); /* however often it was kept from it */
    return 0;
}

} // namespace library_checks
