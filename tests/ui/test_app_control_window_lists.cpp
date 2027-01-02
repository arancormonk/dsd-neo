// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* APP_CONTROL_WINDOW_LISTS: the desktop window's old lists as the first library has them (window_lists.h). Each case
 * writes a data folder as the window has it and looks at the records and the files to copy that come of it. After each
 * the folder is byte for byte what it was. All names, ids, keys and frequencies are made up. */

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/import_record.h>
#include <dsd-neo/runtime/radioreference_generate.h>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <dsd-neo/app_control/library_owners.h>
#include <unistd.h>
#endif

#include "../test_support/test_env.h"
#include "../test_support/test_support.h"
#include "../test_support/withheld_file.h"
#include "backup_content.h"
#include "library_commit.h"
#include "library_files.h"
#include "stored_json.h"
#include "stored_record_checks.h"
#include "terminal_systems.h"
#include "text_rules.h"
#include "window_lists.h"

namespace {

using dsd_library::Damage;
using dsd_library::Fields;
using dsd_library::ImportCopy;
using dsd_library::ImportPlace;
using dsd_library::Row;
using dsd_library::Store;
using dsd_library::TerminalSystems;
using dsd_library::Text;
using dsd_library::WindowLists;
using Change = dsd_library::Change;
using Files = std::map<std::string, std::string>;

constexpr const char* kSystems = "saved_systems.json";
constexpr const char* kLists = "scan_lists.json";
constexpr const char* kProfiles = "decryption_profiles.json";
constexpr const char* kIndex = "imported_files.json";
constexpr const char* kRanges = "signal-search-ranges.json";
constexpr const char* kMap = "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,";
constexpr const char* kTargets =
    "id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\na,p25-trunk,851012500,";

/* The window's data folder, with '/' on every system, as Qt has it. */
std::string g_data;

Text
wide(const std::string& text) {
    return dsd_session::from_c_text(text);
}

/* @p text with '"' for each single quote, the data folder for '@', and a UUID that ends in the digit after a '#'. */
std::string
filled(const std::string& text) {
    std::string out;
    for (const char c : text) {
        out += c == '\''  ? "\""
               : c == '@' ? g_data
               : c == '#' ? "00000000-0000-4000-8000-00000000000"
                          : std::string(1, c);
    }
    return out;
}

void
put(const std::string& name, const std::string& text) {
    const std::string path = g_data + "/" + name;
    CHECK(dsd_library::make_folders(path.substr(0, path.rfind('/'))) == 0);
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wb");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
}

/* What the folder has, by the names of the files. */
Files
all_files() {
    Files out;
    std::vector<std::string> names;
    CHECK(dsd_library::list_files(g_data, &names));
    for (const std::string& name : names) {
        std::string path = g_data;
        path.append("/").append(name);
        out[name] = stored_record_checks::text_of(dsd_library::read_file(path, 100000000).text);
    }
    return out;
}

/* The lists of a folder that has @p files alone, of which those that end in ".json" are written with filled(). */
WindowLists
lists_of(const Files& files, const Fields& settings = Fields()) {
    CHECK(dsd_remove_tree(g_data.c_str()) == 0);
    CHECK(dsd_library::make_folders(g_data) == 0);
    for (const auto& file : files) {
        const bool is_store = file.first.size() > 5 && file.first.compare(file.first.size() - 5, 5, ".json") == 0;
        put(file.first, is_store ? filled(file.second) : file.second);
    }
    const Files before = all_files();
    const WindowLists out = dsd_library::window_lists(g_data, settings);
    CHECK(all_files() == before);
    return out;
}

Text
value(const Fields& fields, const char16_t* key) {
    return dsd_library::text_of(dsd_library::value_in(fields, key));
}

const ImportCopy&
called(const WindowLists& lists, const std::string& name) {
    const std::vector<ImportCopy>& all = lists.holding.imports;
    const auto found =
        std::find_if(all.begin(), all.end(), [&name](const ImportCopy& copy) { return copy.name == name; });
    CHECK(found != all.end());
    return *found;
}

/* The place of a file in the library: "/new/<what it is called>", or "/new/<the import>/<the companion>". */
std::vector<Change::Write>
stores_of(const WindowLists& lists, const TerminalSystems& terminal = TerminalSystems(),
          std::vector<Damage::One>* lost = nullptr) {
    std::vector<Damage::One> all = lists.lost;
    std::vector<Damage::One>* const told = lost != nullptr ? lost : &all;
    return dsd_library::first_stores(lists, terminal, told, [&lists](const ImportPlace& place) {
        const std::string name = lists.holding.imports[place.import].name;
        return wide("/new/" + name + (place.companion.empty() ? "" : "/" + place.companion));
    });
}

std::string
losses(const std::vector<Damage::One>& lost) {
    static const char* const kStores[] = {"systems", "lists", "profiles", "settings"};
    std::string out;
    for (const Damage::One& one : lost) {
        out += (out.empty() ? "" : ", ") + std::string(kStores[static_cast<std::size_t>(one.store)])
               + (one.why == Damage::Why::OldStore     ? " old "
                  : one.why == Damage::Why::KeptBefore ? " kept "
                  : one.why == Damage::Why::OtherId    ? " ids"
                                                       : " ?")
               + one.kept;
    }
    return out;
}

const std::vector<Row>&
rows_of(const std::vector<Change::Write>& stores, Store store) {
    CHECK(stores.size() == 4 && stores[static_cast<std::size_t>(store)].store == store);
    return stores[static_cast<std::size_t>(store)].rows;
}

std::vector<std::string>
names_of(const std::vector<dsd_library::Companion>& companions) {
    std::vector<std::string> out;
    std::transform(companions.begin(), companions.end(), std::back_inserter(out),
                   [](const dsd_library::Companion& companion) { return companion.name; });
    return out;
}

/* A row of the list of imported files for each of @p names in `imports`, of the type @p type. */
std::string
row(const std::string& name, const std::string& type) {
    return "{'path':'@/imports/" + name + "','name':'" + name + "','type':'" + type + "'}";
}

/* @p lists stay where they are, by their names without the data folder. */
std::vector<std::string>
staying(const WindowLists& lists) {
    std::vector<std::string> out;
    std::transform(lists.staying.begin(), lists.staying.end(), std::back_inserter(out), [](const std::string& file) {
        return file.compare(0, g_data.size() + 1, g_data + "/") == 0 ? file.substr(g_data.size() + 1) : file;
    });
    return out;
}

/* ---- The cases ---- */

/* Every field of a record is what it was, those that nobody knows too, but for the paths of files that are copied. */
void
records_stay() {
    const Files files = {
        {kSystems, "[{'uid':'#1','name':'A','freqMhz':'851.0125','decodeFlag':'-ft','trunking':true,'ofTomorrow':[1,2],"
                   "'chanCsvPath':'@/imports/c.csv','groupCsvPath':'@/imports/g.csv','keyCsvPath':'@/imports/k.csv',"
                   "'p25BandplanCsvPath':'@/imports/b.csv','srcCsvPath':'@/elsewhere/s.csv','extraArgs':"
                   "'-G @/imports/g.csv','rrSid':7,'rrSiteId':3,'encKeyType':'basic','encKeyValue':'12'}]"},
        {kLists, "[{'uid':'l','name':'L','targetSource':'csv','targetsCsvPath':'@/imports/t.csv','groupCsvPath':"
                 "'@/imports/g.csv','srcCsvPath':'@/imports/s.csv'},{'uid':'m','name':'M','entries':[{'uid':'e',"
                 "'kind':'system','systemUid':'#1','decryptionProfileUid':'p','of tomorrow':1}]}]"},
        {kProfiles, "[{'uid':'p','label':'P','keySource':'csv','legacyCsvPath':'@/imports/k.csv','mappingCsvPath':"
                    "'@/imports/m.csv','vendorCsvPath':'@/imports/v.csv','runtimeRef':'r','compiled':{'keyCsvPath':"
                    "'@/decryption/p/1.csv','keysDecCsvPath':'@/imports/k.csv','decryptionVendorArgs':["
                    "'--dmr-vertex-ks-csv','@/imports/v.csv','--dmr-vertex-ks-csv=@/imports/v.csv','@/imports/v.csv'],"
                    "'ofTomorrow':1}}]"},
        {kIndex, "[" + row("c.csv", "chan") + "," + row("g.csv", "group") + "," + row("k.csv", "keysDec") + ","
                     + row("b.csv", "p25Bandplan") + "," + row("s.csv", "src") + "," + row("t.csv", "trunkTargets")
                     + "," + row("m.csv", "dmrTgKeys") + "," + row("v.csv", "vertexKeys") + "]"},
        {"imports/c.csv", "channel,frequency\n1,851012500\n"},
        {"imports/g.csv", "id,mode,name\n1,D,One\n"},
        {"imports/k.csv", "1,2\n"},
        {"imports/b.csv", "b"},
        {"imports/s.csv", "s"},
        {"imports/t.csv", std::string(kTargets) + ",,,\n"},
        {"imports/m.csv", "m"},
        {"imports/v.csv", "v"},
        {"imports/nobody.csv", "nobody names it, and it is in no list"},
        {"elsewhere/s.csv", "the user's"},
    };
    const WindowLists lists = lists_of(files);
    CHECK(lists.obstacle.reason == DSD_APP_LISTS_NO_REASON && lists.damaged.empty() && lists.staying.empty());
    const std::vector<Change::Write> stores = stores_of(lists);
    CHECK(lists.holding.imports.size() == 8);
    const std::map<Store, std::vector<Text>> paths = {
        {Store::Systems, {u"chanCsvPath", u"groupCsvPath", u"keyCsvPath", u"p25BandplanCsvPath"}},
        {Store::ScanLists, {u"groupCsvPath", u"srcCsvPath", u"targetsCsvPath"}},
        {Store::Profiles, {u"legacyCsvPath", u"mappingCsvPath", u"vendorCsvPath"}}};
    for (const auto& store : paths) {
        const std::string text = filled(files.at(store.first == Store::Systems     ? kSystems
                                                 : store.first == Store::ScanLists ? kLists
                                                                                   : kProfiles));
        const std::vector<Row> before = dsd_library::split_rows(store.first, text.data(), text.size(), "").rows;
        const std::vector<Row>& after = rows_of(stores, store.first);
        CHECK(before.size() == after.size());
        Fields expected = before[0].fields;
        for (const Text& key : store.second) {
            const Text path = value(before[0].fields, key.c_str());
            expected[key] = dsd_library::text_json(u"/new/" + path.substr(path.rfind(u'/') + 1));
        }
        if (store.first == Store::Profiles) { /* what was made of it keeps its own files, and names the copies */
            expected[u"compiled"] = stored_record_checks::fields(filled(
                "{'v':{'keyCsvPath':'@/decryption/p/1.csv','keysDecCsvPath':'/new/k.csv','decryptionVendorArgs':["
                "'--dmr-vertex-ks-csv','/new/v.csv','--dmr-vertex-ks-csv=/new/v.csv','@/imports/v.csv'],"
                "'ofTomorrow':1}}"))[u"v"];
        }
        CHECK(after[0].fields == expected && after[0].uid == before[0].uid);
        CHECK(after.back().fields == (after.size() > 1 ? before.back().fields : expected));
    }
}

/* What the list of imported files says of a file is in its record: the nine types, what became of encrypted talkgroups,
   and RadioReference's sites. */
void
index_rows() {
    const std::map<std::string, std::string> kinds = {
        {"group", "group"},       {"chan", "chan"},        {"p25Bandplan", "iden"},
        {"src", "src"},           {"keysDec", "keysDec"},  {"keysHex", "keysHex"},
        {"vertexKeys", "vertex"}, {"dmrTgKeys", "tgkeys"}, {"trunkTargets", "targets"}};
    Files files;
    std::string rows;
    for (const auto& kind : kinds) {
        files["imports/" + kind.first + ".csv"] = kind.first == "chan"           ? "channel,frequency\n1,2\n"
                                                  : kind.first == "trunkTargets" ? std::string(kTargets) + ",,,\n"
                                                                                 : "x";
        rows += "{'path':'@/imports/" + kind.first + ".csv','name':'My " + kind.first + "','type':'" + kind.first
                + "','accepted':5,'skipped':1,'importedAt':1700000000},";
    }
    files["imports/County group.csv"] = "x";
    files["imports/County chan.csv"] = "channel,frequency\n1,2\n";
    files["imports/.hidden.csv"] = "x";
    files[kIndex] = "[" + rows
                    + "{'path':'@/imports/County group.csv','name':'County','type':'group','origin':'radioreference',"
                      "'rrSid':7,'rrKind':'group','rrPartialEnc':false},"
                      "{'path':'@/imports/County chan.csv','name':'Channels','type':'chan','origin':'radioreference',"
                      "'rrSid':7,'rrKind':'chan','rrSiteIds':'12,34','rrEncryptionPolicy':1},"
                      "{'path':'@/imports/.hidden.csv','name':'','type':'group'},"
                      "{'path':'@/imports/src.csv','name':'again','type':'src'},"
                      "{'path':'@/imports/gone.csv','name':'gone','type':'src'}]";
    const WindowLists lists = lists_of(files);
    CHECK(lists.holding.imports.size() == kinds.size() + 3 && lists.staying.empty());
    for (const auto& kind : kinds) {
        const ImportCopy copy = called(lists, "My " + kind.first);
        CHECK(copy.record.rr.kind == kind.second && copy.record.usable == 5 && copy.record.malformed == 1);
        CHECK(copy.record.rr.imported_at == 1700000000 && copy.record.policy == DSD_RR_TG_EXCLUDE_FULL_AND_PARTIAL);
        CHECK(copy.file == g_data + "/imports/" + kind.first + ".csv");
    }
    const dsd_import_record groups = called(lists, "County").record;
    const dsd_import_record channels = called(lists, "Channels").record;
    CHECK(groups.rr.sid == 7 && groups.policy == DSD_RR_TG_EXCLUDE_FULL && groups.rr.partial_enc_as_de == 0);
    CHECK(channels.rr.sid == 7 && channels.policy == 1 && std::string(channels.rr.site_ids) == "12,34");
    CHECK(called(lists, ".hidden.csv").record.rr.sid == 0);
}

/* A bundle comes whole, and a record that names a file in it names that afterwards. A list that is damaged or has a
   relative name that leads anywhere but down to a file of its bundle stays where it is, and so does what only a record
   names; the records name it there. */
void
bundles() {
    const Files files = {
        {kIndex,
         "[{'path':'@/imports/bundles/a/t.csv','name':'targets','type':'trunkTargets','bundleRoot':"
         "'@/imports/bundles/a'},{'path':'@/imports/map.csv','name':'map','type':'chan','bundleRoot':"
         "'@/imports/bundles/b'},{'path':'@/imports/loose.csv','name':'loose','type':'trunkTargets'},"
         "{'path':'@/imports/bundles/a/nobody names it','name':'half','type':'of tomorrow'},"
         "{'path':'@/imports/k.csv','name':'keys','type':'keysHex'},"
         "{'path':'@/imports/deep/up.csv','name':'up','type':'chan'},"
         "{'path':'@/imports/folder','name':'folder','type':'src'},"
         "{'path':'@/imports/other.csv','name':'other','type':'of tomorrow'},"
         "{'path':'@/imports/other.csv','name':'other','type':'src'},{'path':'@/elsewhere/mine.csv','name':"
         "'mine','type':'src'},{'path':'@/imports/open.csv','name':'open','type':'chan'},"
         "{'path':'@/imports/bundles/c/m.csv','name':'around','type':'chan','bundleRoot':'@/imports/bundles/c'},"
         "{'path':'@/imports/broken.csv','name':'broken','type':'chan','rrSid':7,'rrKind':'chan','rrSiteIds':"
         "'1'}]"},
        {kSystems,
         "[{'uid':'#1','name':'A','chanCsvPath':'@/imports/bundles/a/r/0.csv','keyCsvPath':'@/imports/"
         "k.csv','keyCsvHex':true},"
         "{'uid':'#2','name':'B','chanCsvPath':'@/imports/deep/up.csv','groupCsvPath':'@/imports/unlisted.csv',"
         "'srcCsvPath':'@/elsewhere/mine.csv'},{'uid':'#4','name':'D','chanCsvPath':'@/imports/bundles/a/r/"
         "1.csv','srcCsvPath':'@/imports/bundles/a/r/1.csv'},"
         "{'uid':'#3','name':'C','srcCsvPath':'@/imports/other.csv','chanCsvPath':"
         "'@/imports/k.csv','keyCsvPath':'@/imports/k.csv','keyCsvHex':true,'groupCsvPath':"
         "'@/imports/bundles/a/nobody names it'}]"},
        {"imports/bundles/a/t.csv", std::string(kTargets) + "r/0.csv,,,\n"},
        {"imports/bundles/a/r/0.csv", std::string(kMap) + "1.csv\n"},
        {"imports/bundles/a/r/1.csv", "keys"},
        {"imports/bundles/a/nobody names it", "x"},
        {"imports/map.csv", std::string(kMap) + "bundles/b/2.csv\n"},
        {"imports/bundles/b/2.csv", "keys"},
        {"imports/loose.csv", std::string(kTargets) + "loose map.csv,,,\n"},
        {"imports/loose map.csv", std::string(kMap) + "k.csv\n"},
        {"imports/k.csv", "keys"},
        {"imports/deep/up.csv", std::string(kMap) + "../k.csv\n"},
        {"imports/folder/x", "x"},
        {"imports/other.csv", "x"},
        {"imports/unlisted.csv", "x"},
        {"elsewhere/mine.csv", "x"},
        {"imports/open.csv", std::string(kMap) + "gone.csv\n"},
        {"imports/bundles/c/m.csv", std::string(kMap) + "../c/2.csv\n"},
        {"imports/bundles/c/2.csv", "x"},
        {"imports/broken.csv", std::string(4, '\0')},
    };
    const WindowLists lists = lists_of(files);
    CHECK(names_of(called(lists, "targets").companions)
          == std::vector<std::string>({"nobody names it", "r/0.csv", "r/1.csv"}));
    CHECK(names_of(called(lists, "map").companions) == std::vector<std::string>({"bundles/b/2.csv"}));
    CHECK(called(lists, "keys").companions.empty());
    CHECK(lists.holding.imports.size() == 3 && lists.damaged.empty());
    CHECK(staying(lists)
          == std::vector<std::string>({"elsewhere/mine.csv", "imports/broken.csv", "imports/bundles/a/nobody names it",
                                       "imports/bundles/c/m.csv", "imports/deep/up.csv", "imports/folder",
                                       "imports/loose.csv", "imports/open.csv", "imports/other.csv",
                                       "imports/unlisted.csv"}));
    const std::vector<Change::Write> stores = stores_of(lists);
    const Fields& system = rows_of(stores, Store::Systems)[0].fields;
    CHECK(value(system, u"chanCsvPath") == u"/new/targets/r/0.csv" && value(system, u"keyCsvPath") == u"/new/keys");
    const Fields& other = rows_of(stores, Store::Systems)[1].fields;
    CHECK(value(other, u"chanCsvPath") == wide(g_data + "/imports/deep/up.csv"));
    CHECK(value(other, u"groupCsvPath") == wide(g_data + "/imports/unlisted.csv"));
    CHECK(value(other, u"srcCsvPath") == wide(g_data + "/elsewhere/mine.csv"));
    /* A file of a bundle that a system takes for a channel map, and that no list of the bundle does. */
    const Fields& fourth = rows_of(stores, Store::Systems)[2].fields;
    CHECK(value(fourth, u"chanCsvPath") == wide(g_data + "/imports/bundles/a/r/1.csv"));
    CHECK(value(fourth, u"srcCsvPath") == u"/new/targets/r/1.csv");
    /* The first row of a file counts. And a file of keys that a system takes for a channel map stays that for it. */
    const Fields& third = rows_of(stores, Store::Systems)[3].fields;
    CHECK(value(third, u"groupCsvPath") == wide(g_data + "/imports/bundles/a/nobody names it"));
    CHECK(value(third, u"srcCsvPath") == wide(g_data + "/imports/other.csv"));
    CHECK(value(third, u"chanCsvPath") == wide(g_data + "/imports/k.csv")
          && value(third, u"keyCsvPath") == u"/new/keys");
}

/* A path that is another file's once `$` or `~` is filled in, or that no system can open, is left as it is, and so is the
   file that its text names. */
void
odd_paths() {
    CHECK(dsd_test_setenv("DSD_NEO_TEST_GROUPS", "County", 1) == 0);
    const std::string odd = "@/imports/$DSD_NEO_TEST_GROUPS.csv";
    const WindowLists lists = lists_of(
        {{kIndex, "[" + row("$DSD_NEO_TEST_GROUPS.csv", "group") + "," + row("County.csv", "group") + ","
                      + row("keys.csv", "vertexKeys") + "]"},
         {kSystems,
          "[{'uid':'#1','name':'A','groupCsvPath':'" + odd
              + "'},{'uid':'#2','name':'B','groupCsvPath':"
                "'@/imports//./County.csv'},{'uid':'#3','name':'C','groupCsvPath':'@/imports/x/../County.csv'}]"},
         {kProfiles, "[{'uid':'p','vendorCsvPath':'@/imports/keys.csv\\u0000.old'},"
                     "{'uid':'q','vendorCsvPath':'@/imports/keys.csv\\ud800'}]"},
         {"imports/$DSD_NEO_TEST_GROUPS.csv", "x"},
         {"imports/County.csv", "x"},
         {"imports/keys.csv", "x"}});
    CHECK(dsd_test_unsetenv("DSD_NEO_TEST_GROUPS") == 0);
    CHECK(lists.holding.imports.size() == 2 && staying(lists).size() == 1 && lists.holding.places.size() == 1);
    const std::vector<Change::Write> stores = stores_of(lists);
    CHECK(value(rows_of(stores, Store::Systems)[0].fields, u"groupCsvPath") == wide(filled(odd)));
    CHECK(value(rows_of(stores, Store::Systems)[1].fields, u"groupCsvPath") == u"/new/County.csv");
    CHECK(value(rows_of(stores, Store::Systems)[2].fields, u"groupCsvPath")
          == wide(g_data + "/imports/x/../County.csv"));
    for (const Row& profile : rows_of(stores, Store::Profiles)) {
        CHECK(value(profile.fields, u"vendorCsvPath").compare(0, 5, u"/new/") != 0);
    }
}

#ifndef _WIN32
void
make_link(const std::string& target, const std::string& name) {
    CHECK(symlink(target.c_str(), (g_data + "/" + name).c_str()) == 0);
}

/* What has a link in it or is too large stays, with its whole bundle, and holds nothing up. */
void
links_and_sizes() {
    Files files = {{kSystems, "[{'uid':'#1','name':'A','chanCsvPath':'@/imports/map.csv'}]"},
                   {"imports/k.csv", "x"},
                   {"imports/map.csv", std::string(kMap) + "alias/2.csv\n"},
                   {"elsewhere/x", "x"}};
    std::string rows = row("link.csv", "group")
                       + ",{'path':'@/imports/map.csv','name':'map','type':'chan','bundleRoot':"
                         "'@/imports/bundles/map'},{'path':'@/imports/k.csv','name':'k','type':"
                         "'src','bundleRoot':'@/imports/bundles/none'}";
    for (const char* const name : {"link", "large", "map"}) {
        const std::string folder = std::string("imports/bundles/") + name;
        files[folder + "/a.csv"] = "x";
        files[folder + "/2.csv"] = "x";
        rows.append(",{'path':'@/").append(folder).append("/a.csv','name':'").append(name);
        rows.append("','type':'src','bundleRoot':'@/").append(folder).append("'}");
    }
    files[kIndex] = "[" + rows + "]";
    (void)lists_of(files);
    make_link(g_data + "/imports/k.csv", "imports/link.csv");
    make_link("a.csv", "imports/bundles/link/b.csv");
    make_link(g_data + "/imports/bundles/map", "imports/alias");
    CHECK(truncate((g_data + "/imports/bundles/large/2.csv").c_str(), dsd_library::kMostImportBytes + 1) == 0);
    const WindowLists lists = dsd_library::window_lists(g_data, Fields());
    CHECK(lists.obstacle.reason == DSD_APP_LISTS_NO_REASON && lists.holding.imports.size() == 1);
    CHECK(called(lists, "map").file == g_data + "/imports/bundles/map/a.csv");
    CHECK(staying(lists)
          == std::vector<std::string>({"imports/bundles/large/a.csv", "imports/bundles/link/a.csv", "imports/k.csv",
                                       "imports/link.csv", "imports/map.csv"}));
    for (const char* const name : {"imports/link.csv", "imports/bundles/link/b.csv", "imports/alias"}) {
        CHECK(dsd_remove_file((g_data + "/" + name).c_str()) == 0);
    }
}
#endif

/* A file of `imports` that is gone is named by no system and no scan list any more, as after any start of the window. A
   profile keeps the name. */
void
gone_files() {
    const std::string site = "'rrSid':7,'rrSiteId':3,'siteName':'S'";
    const Files files = {
        {kIndex, "[{'path':'@/imports/own.csv','name':'own','type':'group','rrSid':0},"
                 "{'path':'@/imports/rr.csv','name':'rr','type':'group','rrSid':7}]"},
        {kSystems, "[{'uid':'#1','name':'own','groupCsvPath':'@/imports/own.csv'," + site
                       + "},{'uid':'#2','name':'rr','groupCsvPath':'@/imports/rr.csv'," + site
                       + "},{'uid':'#3','name':'map','chanCsvPath':'@/imports/unlisted.csv'," + site
                       + "},{'uid':'#4','name':'elsewhere','groupCsvPath':'@/imports/../no/where.csv'," + site
                       + "},{'uid':'#5','name':'spelled','groupCsvPath':'@/./imports//own.csv'," + site + "}]"},
        {kLists, "[{'uid':'l','name':'L','targetSource':'csv','targetsCsvPath':'@/imports/t.csv','groupCsvPath':"
                 "'@/imports/own.csv','isDraft':false}]"},
        {kProfiles, "[{'uid':'p','label':'P','keySource':'csv','legacyCsvPath':'@/imports/k.csv','compiled':"
                    "{'keysDecCsvPath':'@/imports/k.csv'}}]"},
    };
    const WindowLists lists = lists_of(files);
    CHECK(lists.obstacle.reason == DSD_APP_LISTS_NO_REASON && lists.holding.imports.empty());
    const std::vector<Change::Write> stores = stores_of(lists);
    const std::vector<Row>& systems = rows_of(stores, Store::Systems);
    CHECK(value(systems[0].fields, u"groupCsvPath").empty() && value(systems[0].fields, u"rrSiteId") == u"3");
    CHECK(value(systems[1].fields, u"groupCsvPath").empty() && value(systems[1].fields, u"rrSiteId") == u"0");
    CHECK(value(systems[2].fields, u"chanCsvPath").empty() && value(systems[2].fields, u"rrSiteId") == u"0");
    CHECK(value(systems[3].fields, u"groupCsvPath") == wide(g_data + "/imports/../no/where.csv")
          && value(systems[3].fields, u"rrSiteId") == u"3");
    CHECK(value(systems[4].fields, u"groupCsvPath").empty() && value(systems[4].fields, u"rrSiteId") == u"3");
    const Fields& list = rows_of(stores, Store::ScanLists)[0].fields;
    CHECK(value(list, u"targetsCsvPath").empty() && value(list, u"groupCsvPath").empty());
    CHECK(value(list, u"isDraft") == u"true");
    const Fields& profile = rows_of(stores, Store::Profiles)[0].fields;
    CHECK(profile.count(u"compiled") == 1 && value(profile, u"legacyCsvPath") == wide(g_data + "/imports/k.csv"));
}

/* What is damaged gives what can be told of it, and is named. Nothing at all gives a library without records. */
void
damaged() {
    const WindowLists nothing = lists_of({});
    CHECK(nothing.obstacle.reason == DSD_APP_LISTS_NO_REASON && nothing.damaged.empty() && nothing.lost.empty());
    CHECK(rows_of(stores_of(nothing), Store::Systems).empty());
    CHECK(rows_of(stores_of(nothing), Store::Settings).size() == 1);

    const WindowLists lists = lists_of({{kSystems, "[1,{'uid':'#1','name':'A','groupCsvPath':'@/imports/g.csv'}]"},
                                        {kLists, "no list"},
                                        {kProfiles, ""},
                                        {std::string(kRanges) + "/x", "a folder"},
                                        {kIndex, "[42," + row("g.csv", "group") + "]"},
                                        {"imports/g.csv", "x"}});
    CHECK(lists.obstacle.reason == DSD_APP_LISTS_NO_REASON && lists.holding.imports.size() == 1);
    CHECK(lists.damaged == std::vector<std::string>({kSystems, kLists, kProfiles, kRanges, kIndex}));
    CHECK(value(rows_of(stores_of(lists), Store::Systems).at(0).fields, u"groupCsvPath") == u"/new/g.csv");
    /* Whoever was in one of them may still own something; the ranges own nothing. */
    CHECK(losses(lists.lost)
          == "systems old saved_systems.json, lists old scan_lists.json, "
             "profiles old decryption_profiles.json, systems old imported_files.json");
    /* So may those of an earlier one that was saved over since, however long ago that is. */
    const WindowLists again = lists_of({{kSystems, "[]"},
                                        {std::string(kSystems) + ".unreadable-3", "["},
                                        {std::string(kLists) + ".unreadable-1", "["},
                                        {std::string(kRanges) + ".unreadable-1", "["}});
    CHECK(again.damaged.empty()
          && losses(again.lost)
                 == "systems kept saved_systems.json.unreadable-3, "
                    "lists kept scan_lists.json.unreadable-1");
}

/* What was made of a profile is as it was, whatever it is, and a name that no file can have holds nothing up. */
void
kept_as_they_are() {
    const std::string profiles = "[{'uid':'p','compiled':null,'legacyCsvPath':'@/imports/k.csv'},{'uid':'q','compiled':"
                                 "{'decryptionVendorArgs':7,'keysDecCsvPath':'@/imports/k.csv'}}]";
    const std::string name = std::string(300, 'n') + ".csv";
    const WindowLists lists = lists_of({{kProfiles, profiles},
                                        {kIndex, "[" + row("k.csv", "keysDec") + "," + row(name, "group") + "]"},
                                        {kSystems, "[{'uid':'#1','groupCsvPath':'@/imports/" + name + "'}]"},
                                        {"imports/k.csv", "x"}});
    CHECK(lists.obstacle.reason == DSD_APP_LISTS_NO_REASON);
    const std::vector<Change::Write> stores = stores_of(lists);
    const std::vector<Row>& rows = rows_of(stores, Store::Profiles);
    CHECK(stored_record_checks::text_of(rows[0].fields.at(u"compiled")) == "null");
    CHECK(value(rows[0].fields, u"legacyCsvPath") == u"/new/k.csv");
    CHECK(stored_record_checks::text_of(rows[1].fields.at(u"compiled"))
          == filled("{'decryptionVendorArgs':7,'keysDecCsvPath':'/new/k.csv'}"));
#ifndef _WIN32 /* there a file of such a name is not found, as if it was gone */
    CHECK(staying(lists).size() == 1);
    CHECK(value(rows_of(stores, Store::Systems)[0].fields, u"groupCsvPath") == wide(g_data + "/imports/" + name));
#endif
}

/* What cannot be read this time, or not be in a library, and nothing else is told then. */
void
obstacles() {
    const Files systems = {{kSystems, "[{'uid':'#1','name':'A'}]"}};
    Files files = systems;
    files[kLists] = "[{'uid':'l','name':'" + std::string(17U << 20U, 'x') + "'}]";
    const WindowLists large = lists_of(files);
    CHECK(large.obstacle.reason == DSD_APP_LISTS_TOO_LARGE && large.obstacle.name == kLists);
    CHECK(large.holding.of(Store::Systems).empty());

#ifndef _WIN32 /* where so many files take long, and a link needs a right */
    files = systems;
    std::string rows;
    for (int i = 0; i < 4097; ++i) {
        const std::string name = "imports/" + std::to_string(i) + ".csv";
        files[name] = "x";
        rows += (i == 0 ? "" : ",") + ("{'path':'@/" + name + "','name':'n','type':'src'}");
    }
    files[kIndex] = "[" + rows + "]";
    const WindowLists many = lists_of(files);
    CHECK(many.obstacle.reason == DSD_APP_LISTS_TOO_MANY && many.holding.imports.empty());

    /* A link to a disk that is not there now, also of the data folder itself. */
    const std::string usual = g_data;
    g_data += "/gone/data";
    CHECK(symlink("/no/such/disk", (usual + "/gone").c_str()) == 0);
    CHECK(dsd_library::window_lists(g_data, Fields()).obstacle.reason == DSD_APP_LISTS_UNREADABLE);
    CHECK(dsd_remove_file((usual + "/gone").c_str()) == 0);
    g_data = usual;
    for (const char* const name : {kLists, "imports"}) {
        (void)lists_of(systems);
        std::string link = g_data;
        link.append("/").append(name);
        CHECK(symlink("/no/such/disk", link.c_str()) == 0);
        const WindowLists lists = dsd_library::window_lists(g_data, Fields());
        CHECK(lists.obstacle.reason == DSD_APP_LISTS_UNREADABLE && lists.obstacle.name == link);
        CHECK(dsd_remove_file(link.c_str()) == 0);
    }

    /* An imported file behind such a link is not gone, whether it is in the list or only named. */
    for (const char* const store : {kIndex, kSystems}) {
        (void)lists_of({{store, std::string(store) == kIndex ? "[" + row("sub/map.csv", "chan") + "]"
                                                             : "[{'uid':'#1','chanCsvPath':'@/imports/sub/map.csv'}]"},
                        {"imports/x", "x"}});
        make_link("/no/such/disk", "imports/sub");
        const WindowLists lists = dsd_library::window_lists(g_data, Fields());
        CHECK(lists.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
        CHECK(lists.obstacle.name == g_data + "/imports/sub/map.csv");
        CHECK(dsd_remove_file((g_data + "/imports/sub").c_str()) == 0);
    }

    /* A store behind a link to a file is read. */
    (void)lists_of({{"elsewhere.json", systems.at(kSystems)}});
    make_link("elsewhere.json", kSystems);
    const WindowLists linked = dsd_library::window_lists(g_data, Fields());
    CHECK(linked.holding.of(Store::Systems).size() == 1 && linked.damaged.empty());
    CHECK(dsd_remove_file((g_data + "/" + kSystems).c_str()) == 0);
#endif

    /* An imported file, or one of its bundle, that nobody may open now. */
    (void)lists_of({{kIndex, "[{'path':'@/imports/bundles/a/a.csv','name':'a','type':'src','bundleRoot':"
                             "'@/imports/bundles/a'}]"},
                    {"imports/bundles/a/a.csv", "x"},
                    {"imports/bundles/a/b.csv", "x"}});
    for (const char* const name : {"/imports/bundles/a/a.csv", "/imports/bundles/a/b.csv"}) {
        const std::string file = g_data + name;
        if (dsd_test_withhold(file.c_str()) == 0) {
            DSD_FPRINTF(stderr, "NOT CHECKED: a file that cannot be read: this user may read every one\n");
            break;
        }
        const WindowLists lists = dsd_library::window_lists(g_data, Fields());
        dsd_test_give_back();
        CHECK(lists.obstacle.reason == DSD_APP_LISTS_UNREADABLE && lists.obstacle.name == file);
    }
}

/* The settings: the window's, the ranges, and of config.ini what the window has not. The terminal's systems come after
   the window's, and who has no id gets one. */
void
with_the_terminals() {
    const Fields settings =
        stored_record_checks::fields(filled("{'rr/username':'','decode/autoPpm':false,'tuner/ppm':3,"
                                            "'listen/lastStartedCompanions':['m']}"));
    const WindowLists lists = lists_of({{kSystems, "[{'uid':'#1','name':'A'},{'uid':'#1','name':'B'},{'name':'C'}]"},
                                        {kLists, "[{'name':'L','entries':[{'kind':'freq'}]}]"},
                                        {kRanges, "[ {'name' : 'Marine'} ]"}},
                                       settings);
    TerminalSystems terminal;
    terminal.systems.emplace_back();
    terminal.systems.back().fields =
        stored_record_checks::fields("{\"name\":\"T\",\"freqMhz\":\"450\",\"addedBy\":\"terminal\"}");
    terminal.settings =
        stored_record_checks::fields(filled("{'rr/username':'somebody','rr/appKey':'made up','decode/autoPpm':true}"));
    std::vector<Damage::One> lost;
    const std::vector<Change::Write> stores = stores_of(lists, terminal, &lost);
    CHECK(losses(lost) == "systems ids"); /* of the second one with an id; who never had one lost nothing */
    CHECK(stored_record_checks::object(rows_of(stores, Store::Settings)[0].fields)
          == filled("{'decode/autoPpm':false,'listen/lastStartedCompanions':['m'],'rr/appKey':'made up',"
                    "'rr/username':'somebody','search/ranges':"
                    "[{'name':'Marine'}],'tuner/ppm':3}"));
    const std::vector<Row>& systems = rows_of(stores, Store::Systems);
    CHECK(systems.size() == 4 && systems[0].uid == wide(filled("#1")) && value(systems[3].fields, u"name") == u"T");
    for (std::size_t i = 0; i < systems.size(); ++i) {
        CHECK(!systems[i].uid.empty() && value(systems[i].fields, u"uid") == systems[i].uid);
        CHECK(std::none_of(systems.begin(), systems.begin() + static_cast<std::ptrdiff_t>(i),
                           [&](const Row& other) { return other.uid == systems[i].uid; }));
    }
    const Row& list = rows_of(stores, Store::ScanLists)[0];
    CHECK(!list.uid.empty() && !dsd_library::read_scan_list(list.fields).entries.at(0).uid.empty());
}

/* A system of the terminal is left out only where the window has the same one: what a start would do tells, not a file
   that both name. */
void
the_same_system() {
    const std::string common = "'sourceType':'usb','freqMhz':'851.0125','decodeFlag':'-ft','trunking':true,";
    const std::string files = "'chanCsvPath':'/i/A chan.csv','groupCsvPath':'/i/A group.csv'";
    const std::string window =
        "[{'uid':'#1','name':'My county','lastHeard':5,'rrSid':7,'rrSiteId':1,'siteName':'A','siteLat':"
        "1.5,'siteLon':2.5,'hasSitePos':true,'rrSiteFreqsHz':[851012500],"
        + common + files;
    const auto count = [&window](const std::string& terminal, const std::string& more = std::string()) {
        const WindowLists lists = lists_of({{kSystems, window + more + "}]"}});
        TerminalSystems other;
        other.systems.emplace_back();
        other.systems.back().fields = stored_record_checks::fields(filled("{'addedBy':'terminal'," + terminal + "}"));
        const std::vector<Change::Write> stores = stores_of(lists, other);
        const std::vector<Row>& systems = rows_of(stores, Store::Systems);
        CHECK(value(systems.at(0).fields, u"name") == u"My county");
        return systems.size();
    };
    /* The same site, imported in both programs and called otherwise; what the terminal leaves out or spells otherwise. */
    const std::string named = "'name':'County \xE2\x80\x94 A','rtlSerial':'','rrSid':7,'rrSiteId':1,'siteName':'A',";
    CHECK(count(named + common + files) == 1);
    CHECK(count(named + common + "'chanCsvPath':'/i/./A chan.csv','groupCsvPath':'/i//A group.csv'") == 1);
    CHECK(count(named + common + files + ",'host':'192.0.2.10','port':1234,'airspy':{'serial':'1'},'filePath':'/a.wav'")
          == 1);
    /* Another site with the same list of radio IDs, the same site on another receiver, and one with other files. */
    CHECK(count("'name':'B','sourceType':'usb','freqMhz':'852.5','decodeFlag':'-ft','trunking':true," + files) == 2);
    CHECK(count(named + common + "'chanCsvPath':'/i/B chan.csv','groupCsvPath':'/i/A group.csv'") == 2);
    CHECK(count(named + common + files + ",'sourceType':'rtltcp','host':'192.0.2.1','port':1234") == 2);
    /* Two servers are two receivers, and so are two ports of one. */
    const std::string full = named + common + files;
    const std::string server = ",'sourceType':'rtltcp','host':'192.0.2.1','port':1234";
    CHECK(count(full + server, server + ",'rtlSerial':'7'") == 1);
    CHECK(count(full + server, ",'sourceType':'rtltcp','host':'192.0.2.2','port':1234") == 2);
    CHECK(count(full + server, ",'sourceType':'rtltcp','host':'192.0.2.1','port':1235") == 2);
    /* It is added with other antenna power than config.ini has it with: then it is no second one of the window's either,
       whichever of the two that has. */
    const auto count_with = [&](const std::string& settings, const std::string& terminal, const std::string& more) {
        WindowLists lists = lists_of({{kSystems, window + more + "}]"}});
        lists.settings = stored_record_checks::fields(filled(settings));
        TerminalSystems other;
        other.systems.emplace_back();
        other.systems.back().fields = stored_record_checks::fields(filled("{" + full + terminal + "}"));
        return rows_of(stores_of(lists, other), Store::Systems).size();
    };
    const std::string on_airspy = ",'sourceType':'airspy','airspy':{'serial':'1111111111111111','bias_tee':'";
    const char* const other_serial = "{'decode/extraArgs':'--airspy-serial 2222222222222222'}";
    CHECK(count_with(other_serial, on_airspy + "1'}", on_airspy + "0'}") == 1);
    CHECK(count_with(other_serial, on_airspy + "1'}", on_airspy + "1'}") == 1);
    CHECK(count_with("{}", on_airspy + "1'}", on_airspy + "0'}") == 2);
    CHECK(count_with("{'tuner/biasTee':true}", "", ",'biasTee':0") == 1);
    CHECK(count_with("{'tuner/biasTee':true}", "", ",'biasTee':-1") == 1);
    CHECK(count_with("{'tuner/biasTee':true}", "", ",'biasTee':1") == 2);
    for (const char* const more :
         {"'rtlSerial':'42'", "'gainDb':20", "'ppm':'3'", "'avoidSite':true", "'decodeFlag':'-mq'",
          "'extraArgs':'-v 1'", "'decryptionProfileUid':'p'", "'new':1", "'radioSettings':{'squelch':'-50'}"}) {
        std::string terminal = full;
        if (count(terminal.append(",").append(more)) != 2) {
            DSD_FPRINTF(stderr, "dropped: %s\n", more);
            CHECK(false);
        }
    }
}

/* A thousand of each are compared by what they have in common, and not each with every other one. */
void
many_systems() {
    const auto numbered = [](int number, const char* more) {
        const std::string place = std::to_string(number);
        return "{'name':'S" + place + "','sourceType':'usb','freqMhz':'" + std::to_string(450 + number % 50) + "."
               + place + "','decodeFlag':'-ft','chanCsvPath':'/i/" + place
               + " chan.csv','groupCsvPath':'/i/all group.csv'" + more + "}";
    };
    std::string window = "[" + numbered(0, "");
    TerminalSystems terminal;
    for (int i = 1; i < 1000; ++i) {
        window.append(",").append(numbered(i, ""));
    }
    for (int i = 0; i < 1000; ++i) { /* every second one is there too */
        terminal.systems.emplace_back();
        terminal.systems.back().fields =
            stored_record_checks::fields(filled(numbered(i % 2 == 0 ? i : i + 1000, ",'addedBy':'terminal'")));
    }
    const WindowLists lists = lists_of({{kSystems, window + "]"}});
    CHECK(rows_of(stores_of(lists, terminal), Store::Systems).size() == 1500);
}

} // namespace

int
main() {
    char folder[DSD_TEST_PATH_MAX];
    CHECK(dsd_test_mkdtemp(folder, sizeof folder, "dsd_neo_window_lists") != nullptr);
    std::string root = folder;
    std::replace(root.begin(), root.end(), '\\', '/');
    g_data = root + "/Daten \xC3\xBC";
    CHECK(dsd_library::make_folders(g_data) == 0);
    records_stay();
    index_rows();
    bundles();
    odd_paths();
#ifndef _WIN32
    links_and_sizes();
#endif
    gone_files();
    damaged();
    kept_as_they_are();
    obstacles();
    with_the_terminals();
    the_same_system();
    many_systems();
    CHECK(dsd_remove_tree(folder) == 0);
    return 0;
}
