// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_BACKUP: when a record or an imported file of a backup is here already (backup_content.h), and
 * what adding one comes to (test_app_control_backup_plan.cpp). */

#include <algorithm>
#include <cstdio>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "../test_support/test_support.h"
#include "backup_checks.h"
#include "backup_content.h"
#include "library_files.h"
#include "stored_record_checks.h"

namespace backup_checks {

namespace {

std::string g_folder;
int g_files;

} // namespace

std::string
new_file(const std::string& text, const std::string& name) {
    std::string path = g_folder + "/" + std::to_string(g_files++);
    CHECK(name.empty()
          || dsd_library::make_folders((path + "/" + name).substr(0, (path + "/" + name).rfind('/'))) == 0);
    path += name.empty() ? ".csv" : "/" + name;
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wb");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
    return path;
}

std::string
quoted(std::string json) {
    std::replace(json.begin(), json.end(), '\'', '"');
    for (std::size_t at = json.find('#'); at != std::string::npos; at = json.find('#')) {
        json.replace(at, 1, "00000000-0000-4000-8000-00000000000");
    }
    return json;
}

Text
wide(const std::string& ascii) {
    return Text(ascii.begin(), ascii.end());
}

ImportCopy&
Side::import(const std::string& path, const std::string& kind, const std::string& name, const std::string& text) {
    dsd_import_record record = {};
    DSD_SNPRINTF(record.rr.kind, sizeof record.rr.kind, "%s", kind.c_str());
    record.policy = 3;
    ImportCopy copy = dsd_library::import_copy(record, name);
    copy.file = new_file(text);
    holding.places[wide(path)] = {holding.imports.size(), std::string()};
    holding.imports.push_back(copy);
    return holding.imports.back();
}

void
Side::companion(const std::string& path, const std::string& name, const std::string& text) {
    holding.places[wide(path)] = {holding.imports.size() - 1, name};
    holding.imports.back().companions.push_back({name, new_file(text)});
}

void
Side::elsewhere(const std::string& path) {
    holding.elsewhere.insert(wide(path));
}

void
Side::add(Store store, const std::string& json) {
    const std::string text = "[" + quoted(json) + "]";
    const dsd_library::StoredRows read = dsd_library::split_rows(store, text.data(), text.size(), "");
    CHECK(read.state == dsd_library::StoredRows::State::Whole && read.rows.size() == 1);
    holding.of(store).push_back(read.rows.front());
}

namespace {

/* Whether the first records of @p store on both sides are the same. */
bool
same(Store store, const Side& backup, const Side& here) {
    dsd_library::SameContent content(backup.holding, here.holding);
    return content.records(store, backup.holding.of(store).front(), here.holding.of(store).front());
}

/* Whether they are not, whichever of the two is the backup. */
bool
differ(Store store, const Side& a, const Side& b) {
    return !same(store, a, b) && !same(store, b, a);
}

bool
same(Store store, const std::string& backup, const std::string& here) {
    Side a;
    Side b;
    a.add(store, backup);
    b.add(store, here);
    CHECK(same(store, a, b) == same(store, b, a));
    return same(store, a, b);
}

/* ---- Imports ---- */

using Edit = std::function<void(Side* side)>;

/* A channel map from RadioReference with a companion, after @p edit. */
Side
one_import(const Edit& edit) {
    Side out;
    ImportCopy& copy = out.import("/m", "chan", "map.csv", "map");
    copy.record.rr.sid = 7;
    DSD_SNPRINTF(copy.record.rr.site_ids, sizeof copy.record.rr.site_ids, "1,2");
    out.companion("/k", "r/1.csv", "keys");
    if (edit) {
        edit(&out);
    }
    return out;
}

bool
same_import(const Side& backup, const Side& here) {
    dsd_library::SameContent content(backup.holding, here.holding);
    const bool out = content.imports(0, 0) != dsd_library::SameContent::Match::No;
    CHECK((content.imports(0, 0) != dsd_library::SameContent::Match::No) == out
          && content.relied_on().size() == (out ? 1U : 0U));
    return out;
}

void
imports() {
    CHECK(same_import(one_import(nullptr), one_import(nullptr)));
    dsd_rr_recipe recipe = {};
    recipe.present = 1;
    recipe.protocol = DSD_RR_PROTO_P25;
    recipe.tune_hz = 851012500;
    const auto with_recipe = [&recipe](int simulcast) {
        dsd_rr_recipe other = recipe;
        other.simulcast = simulcast;
        return one_import([other](Side* side) { side->holding.imports[0].record.rr.recipe = other; });
    };
    CHECK(same_import(with_recipe(1), with_recipe(1)) && !same_import(with_recipe(1), with_recipe(0)));
    /* A phone drops it. */
    CHECK(same_import(one_import(nullptr), with_recipe(1)) && same_import(with_recipe(1), one_import(nullptr)));
    /* What is only shown, or counted, is none of it. */
    CHECK(same_import(one_import(nullptr), one_import([](Side* side) {
                          dsd_import_record& record = side->holding.imports[0].record;
                          record.counted = 1;
                          record.usable = 3;
                          record.rr.imported_at = 5;
                          DSD_SNPRINTF(record.rr.system_name, sizeof record.rr.system_name, "a");
                      })));
    const std::vector<Edit> edits = {
        [](Side* side) { DSD_SNPRINTF(side->holding.imports[0].record.rr.kind, 8, "group"); },
        [](Side* side) { side->holding.imports[0].name = "Map.csv"; },
        [](Side* side) { side->holding.imports[0].record.rr.sid = 8; },
        [](Side* side) { DSD_SNPRINTF(side->holding.imports[0].record.rr.site_ids, 8, "1"); },
        [](Side* side) { side->holding.imports[0].record.policy = 2; },
        [](Side* side) { side->holding.imports[0].file = new_file("map\n"); },
        [](Side* side) { side->holding.imports[0].file = new_file("Map"); },
        [](Side* side) { side->holding.imports[0].file += "-not-there"; },
        [](Side* side) { side->holding.imports[0].companions[0].file = new_file("Keys"); },
        [](Side* side) { side->holding.imports[0].companions[0].name = "r/2.csv"; },
        [](Side* side) { side->holding.imports[0].companions.clear(); },
    };
    for (const Edit& edit : edits) {
        CHECK(!same_import(one_import(nullptr), one_import(edit))
              && !same_import(one_import(edit), one_import(nullptr)));
    }
    /* A name as a record can keep it, and an answer that only the old key has. */
    dsd_import_record record = {};
    CHECK(dsd_library::import_copy(record, " a\tb ").name == "a b"
          && dsd_library::import_copy(record, "").record.policy == 2);
}

/* A talkgroup list that the decoder has added to is still the backup's, but not the other way, and no other kind. */
void
grown() {
    const std::string list = "id,mode,name\n100,A,Dispatch\n";
    const std::string learned = list + "300,D,Unit,,scope=dmr:1A:2\n";
    const auto one = [](const char* kind, const std::string& text) {
        Side out;
        out.import("/g", kind, "a.csv", text);
        out.add(Store::Systems, "{'uid':'s','groupCsvPath':'/g'}");
        return out;
    };
    CHECK(same_import(one("group", list), one("group", learned)));
    CHECK(!same_import(one("group", learned), one("group", list)));
    CHECK(!same_import(one("group", list), one("group", learned + "301,A,Fire\n")));
    CHECK(!same_import(one("chan", list), one("chan", learned)));
    CHECK(same(Store::Systems, one("group", list), one("group", learned)));
    CHECK(!same(Store::Systems, one("group", learned), one("group", list)));
}

/* ---- Records ---- */

void
systems() {
    const std::string more = "'name':'a','freqMhz':'450.1','encKeyType':'basic','encKeyValue':'5'";
    const std::string one = "{'uid':'1'," + more + "}";
    CHECK(same(Store::Systems, one,
               "{'uid':'2','addedBy':'terminal','filePath':'/r','lastHeard':9,'encKeyConfigured':true," + more + "}"));
    CHECK(
        !same(Store::Systems, one, "{'uid':'1','name':'a','freqMhz':'450.1','encKeyType':'basic','encKeyValue':'6'}"));
    CHECK(
        !same(Store::Systems, one, "{'uid':'1','name':'b','freqMhz':'450.1','encKeyType':'basic','encKeyValue':'5'}"));
    /* As their readers take them: a kind that is stored as a number is another one than its text. */
    CHECK(same(Store::Systems, "{'uid':'1','encKeyType':0,'encKeyValue':'5'}",
               "{'uid':'1','encKeyType':'basic','encKeyValue':'5'}"));
    CHECK(!same(Store::Systems, "{'uid':'1','encKeyType':'0','encKeyValue':'5'}",
                "{'uid':'1','encKeyType':0,'encKeyValue':'5'}"));
    /* What nobody knows is compared as it stands. */
    CHECK(!same(Store::Systems, "{'uid':'1','newer':1}", "{'uid':'1','newer':'1'}"));
    CHECK(!same(Store::Systems, "{'uid':'1','newer':null}", "{'uid':'1'}"));
}

void
profiles() {
    const auto profile = [](const std::string& more) { return "{'uid':'1','label':'p'" + more + "}"; };
    /* What is made of it is none of it, and what is left out is what the reader takes instead. */
    CHECK(same(
        Store::Profiles, profile(""),
        profile(",'compiled':{'encKeyType':'x'},'runtimeRef':'r','pastRuntimeRefs':['q'],'schemaVersion':1,"
                "'protocol':'mixed','mode':'automatic','force':0,'keySource':'managed','keys':[],'legacy':false")));
    CHECK(same(Store::Profiles, profile(",'force':'1','legacyCsvHex':'0'"), profile(",'force':1")));
    CHECK(same(Store::Profiles, profile(",'mode':'direct','directValue':7"),
               profile(",'mode':'direct','directValue':'7'")));
    for (const char* const other : {",'mode':''", ",'mode':'direct'", ",'protocol':'dmr'", ",'force':1", ",'force':'x'",
                                    ",'keySource':'csv'", ",'legacy':true", ",'keys':[{'keyId':1,'material':'5'}]",
                                    ",'schemaVersion':2", ",'directValue':'5'", ",'newer':true"}) {
        CHECK(!same(Store::Profiles, profile(""), profile(other)));
    }
    CHECK(!same(Store::Profiles, profile(",'keys':[{'keyId':1,'material':'5'}]"),
                profile(",'keys':[{'keyId':1,'material':'6'}]")));
    /* Its key file, and where that says that there is one. */
    const auto with_file = [](const std::string& more, const std::string& text) {
        Side out;
        out.import("/k", "keysDec", "k.csv", text);
        out.add(Store::Profiles, "{'uid':'1','legacyCsvPath':'/k'" + more + "}");
        return out;
    };
    CHECK(same(Store::Profiles, with_file("", "1,2"), with_file(",'keySource':'csv'", "1,2")));
    CHECK(!same(Store::Profiles, with_file("", "1,2"), with_file(",'keySource':'managed'", "1,2")));
    CHECK(!same(Store::Profiles, with_file("", "1,2"), with_file("", "1,3")));
}

/* Where two records lead is compared, not what they call it. */
void
references() {
    const auto chain = [](const std::string& prefix, const std::string& key) {
        Side out;
        out.add(Store::Profiles, "{'uid':'" + prefix + "p','label':'p','mode':'direct','directValue':'" + key + "'}");
        out.add(Store::Systems, "{'uid':'#" + prefix + "','name':'s','decryptionProfileUid':'" + prefix + "p'}");
        out.add(Store::ScanLists, "{'uid':'" + prefix + "l','entries':[{'uid':'" + prefix
                                      + "e','kind':'system','systemUid':'#" + prefix + "'},{'uid':'" + prefix
                                      + "f','decryptionProfileUid':'" + prefix + "p'}]}");
        return out;
    };
    CHECK(same(Store::ScanLists, chain("a", "17"), chain("b", "17")));
    /* The key of the profile was changed since: neither the system nor the list is what it was. */
    CHECK(!same(Store::Systems, chain("a", "17"), chain("a", "99")));
    CHECK(!same(Store::ScanLists, chain("a", "17"), chain("a", "99")));

    const auto named = [](const std::string& uid) { return "{'uid':'1','decryptionProfileUid':'" + uid + "'}"; };
    CHECK(same(Store::Systems, named("x"), named("y")) && !same(Store::Systems, named("x"), named("")));
    Side there = chain("a", "17");
    there.add(Store::Systems, named("ap"));
    std::swap(there.holding.of(Store::Systems)[0], there.holding.of(Store::Systems)[1]);
    Side nowhere;
    nowhere.add(Store::Systems, named("ap"));
    CHECK(differ(Store::Systems, nowhere, there));

    /* A path that leads to no import is never one of the backup's, and neither is none. */
    Side with;
    with.import("/g", "group", "g.csv", "x");
    with.add(Store::Systems, "{'uid':'1','groupCsvPath':'/g'}");
    CHECK(same(Store::Systems, with, with));
    for (const char* const path : {"", "/elsewhere"}) {
        Side other;
        other.add(Store::Systems, "{'uid':'1','groupCsvPath':'" + std::string(path) + "'}");
        CHECK(differ(Store::Systems, with, other));
    }
    /* A backup has no file where the record names one that it does not carry: outside of the programs' folders. That is no
       difference, for a system, a profile and what names them, but only that way round. */
    const auto chosen = [](const std::string& path, const std::string& name) {
        Side out;
        if (!path.empty()) {
            out.elsewhere("/own");
        }
        out.add(Store::Profiles, "{'uid':'p','label':'p','legacyCsvPath':'" + path + "'}");
        out.add(Store::Systems,
                "{'uid':'#1','name':'" + name + "','groupCsvPath':'" + path + "','decryptionProfileUid':'p'}");
        out.add(Store::ScanLists, "{'uid':'l','name':'l','targetSource':'csv','targetsCsvPath':'" + path + "'}");
        return out;
    };
    for (const Store store : {Store::Profiles, Store::Systems, Store::ScanLists}) {
        CHECK(same(store, chosen("", "n"), chosen("/own", "n")));
        CHECK(!same(store, chosen("/own", "n"), chosen("", "n")));
        CHECK(!same(store, chosen("/own", "n"), chosen("/own", "n")));   /* the backup says that it has it */
        CHECK(!same(store, chosen("", "n"), chosen("/imports/x", "n"))); /* in `imports`, and nobody can read it */
    }
    CHECK(!same(Store::Systems, chosen("", "m"), chosen("/own", "n")));
    /* A file of a bundle is another one than the import it belongs to. */
    Side inside = one_import([](Side* side) { side->add(Store::Systems, "{'uid':'1','keyCsvPath':'/k'}"); });
    Side primary = one_import([](Side* side) { side->add(Store::Systems, "{'uid':'1','keyCsvPath':'/m'}"); });
    CHECK(same(Store::Systems, inside, inside) && !same(Store::Systems, inside, primary));
}

void
lists() {
    const auto list = [](const std::string& more) { return "{'uid':'1','name':'l'" + more + "}"; };
    const std::string two = ",'entries':[{'uid':'a','freqMhz':'1'},{'uid':'b','freqMhz':'2'}]";
    CHECK(same(Store::ScanLists, list(two), list(",'entries':[{'freqMhz':'1'},{'uid':'z','freqMhz':'2'}]")));
    CHECK(!same(Store::ScanLists, list(two), list(",'entries':[{'freqMhz':'2'},{'freqMhz':'1'}]")));
    CHECK(!same(Store::ScanLists, list(two), list(",'entries':[{'freqMhz':'1'}]")));
    CHECK(!same(Store::ScanLists, list(two), list(",'entries':[{'freqMhz':'1'},{'freqMhz':'2','newer':1}]")));
    /* Entries that a list with a file of targets still has are nothing to it. */
    CHECK(same(Store::ScanLists, list(",'targetSource':'csv'" + two), list(",'targetSource':'csv'")));
}

} // namespace

int
content() {
    imports();
    grown();
    systems();
    profiles();
    references();
    lists();
    return 0;
}

} // namespace backup_checks

int
main() {
    char folder[DSD_TEST_PATH_MAX];
    CHECK(dsd_test_mkdtemp(folder, sizeof folder, "dsd_neo_backup") != nullptr);
    backup_checks::g_folder = folder;
    const int rc = backup_checks::content() + backup_checks::plans();
    CHECK(dsd_remove_tree(folder) == 0);
    return rc;
}
