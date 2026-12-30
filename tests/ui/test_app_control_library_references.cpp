// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_LIBRARY_* for what goes over more than one record: decryption profiles and what names them, files
 * and what names them, several records in one save, pins, and what was started and heard last. Each race in both
 * orders, against a second program. */

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/log.h>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "stored_json.h"
#include "stored_record_checks.h"
#include "text_rules.h"

namespace library_checks {

namespace {

using dsd_library::PickedFile;
using dsd_library::StoredPin;
using dsd_session::MessageId;

/* A profile that a start can use. */
std::string
profile(const std::string& uid, const std::string& protocol, const std::string& mode = "automatic") {
    return R"({"compiled":{"decryptionLegacy":false,"decryptionProfileRef":"r1","decryptionProtocol":")" + protocol
           + R"(","decryptionSelectionMode":")" + mode + R"("},"label":"l","mode":")" + mode + R"(","protocol":")"
           + protocol + R"(","runtimeRef":"r1","uid":")" + uid + R"("})";
}

std::string
system_with(const std::string& more) {
    return std::string(R"({"uid":")") + kSystem + "\"" + (more.empty() ? "" : "," + more) + "}";
}

/* A scan list with the one entry @p entry. */
std::string
list_with(const std::string& entry) {
    return R"({"uid":"list","entries":[)" + entry + "]}";
}

void
put_stores(const std::string& systems, const std::string& lists, const std::string& profiles) {
    put_text(store_file(Store::Systems), "[" + systems + "]");
    put_text(store_file(Store::ScanLists), "[" + lists + "]");
    put_text(store_file(Store::Profiles), "[" + profiles + "]");
}

Saved
save(Library* library, Store store, const std::string& uid, const std::string& draft,
     const std::vector<PickedFile>& files = {}) {
    CHECK(library->load() == Status::Ok);
    return library->save(store, *library->find(store, wide(uid)), fields(draft), files);
}

Saved
remove(Library* library, Store store, const std::string& uid) {
    CHECK(library->load() == Status::Ok);
    return library->remove(store, *library->find(store, wide(uid)));
}

/* Saves @p draft, which must be refused with @p message and change nothing. */
void
check_mismatch(Library* library, Store store, const std::string& uid, const std::string& draft, MessageId message) {
    const std::string before = text_at(store_file(store));
    const Saved saved = save(library, store, uid, draft);
    CHECK(saved.status == Status::ProfileMismatch);
    CHECK(saved.message.id == message);
    CHECK(text_at(store_file(store)) == before);
}

/* ---- Profiles ---- */

/* A saved system and its profile, from both sides. */
void
check_system_and_profile(Library* library) {
    put_stores(system_with(R"("decodeFlag":"-f1")"), "",
               profile("p25", "p25") + "," + profile("dmr", "dmr") + "," + profile("any", "mixed"));
    CHECK(save(library, Store::Systems, kSystem, R"({"decryptionProfileUid":"none"})").status
          == Status::ProfileMissing);
    check_mismatch(library, Store::Systems, kSystem, R"({"decryptionProfileUid":"dmr"})", MessageId::ProfileProtocol);
    CHECK(save(library, Store::Systems, kSystem, R"({"decryptionProfileUid":"p25"})").status == Status::Ok);
    check_mismatch(library, Store::Systems, kSystem, R"({"decodeFlag":"-fs"})", MessageId::ProfileProtocol);
    CHECK(save(library, Store::Systems, kSystem, R"({"decodeFlag":"-fs","decryptionProfileUid":"dmr"})").status
          == Status::Ok);
    /* The profile. */
    check_mismatch(library, Store::Profiles, "dmr",
                   R"({"protocol":"p25","compiled":{"decryptionProfileRef":"r2","decryptionProtocol":"p25"}})",
                   MessageId::ProfileProtocol);
    CHECK(save(library, Store::Profiles, "p25",
               R"({"protocol":"dmr","compiled":{"decryptionProfileRef":"r2","decryptionProtocol":"dmr"}})")
              .status
          == Status::Ok); /* nothing names that one now */
    CHECK(save(library, Store::Profiles, "dmr", R"({"compiled":null})").status == Status::ProfileUnusable);
    CHECK(save(library, Store::Profiles, "dmr", R"({"runtimeRef":"not/one"})").status == Status::ProfileUnusable);
    CHECK(save(library, Store::Profiles, "any", R"({"compiled":null})").status == Status::Ok);
    /* One that has to be saved again first is not named, but a record that has it goes on. */
    CHECK(save(library, Store::Systems, kSystem, R"({"decryptionProfileUid":"any"})").status
          == Status::ProfileUnusable);
    CHECK(save(library, Store::Profiles, "dmr", R"({"label":"other"})").status == Status::Ok);
    /* What was wrong before is no reason to refuse another change. */
    put_stores(system_with(R"("decodeFlag":"-f1","decryptionProfileUid":"none")"), "", "");
    CHECK(save(library, Store::Systems, kSystem, R"({"name":"n"})").status == Status::Ok);
    CHECK(save(library, Store::Systems, kSystem, R"({"radioSettings":{"squelch":"off"}})").status == Status::Ok);
    CHECK(save(library, Store::Systems, kSystem, R"({"encForceKey":1})").status == Status::Ok);
    CHECK(save(library, Store::Systems, kSystem, R"({"decodeFlag":"-ft"})").status == Status::ProfileMissing);
    /* One that comes back under the id that a system names has to go together with it. */
    CHECK(library->add(Store::Profiles, record(kMark, "none", profile("none", "dmr"))).status
          == Status::ProfileMismatch);
    CHECK(library->add(Store::Profiles, record(kMark, "none", profile("none", "p25"))).status == Status::Ok);
    CHECK(save(library, Store::Systems, kSystem, R"({"decryptionProfileUid":""})").status == Status::Ok);
    /* A reference may be stored as a number. */
    put_stores(system_with(R"("decodeFlag":"-f1")"), "",
               R"({"compiled":{"decryptionProfileRef":42,"decryptionProtocol":"p25"},"runtimeRef":42,"uid":"n"})");
    CHECK(save(library, Store::Systems, kSystem, R"({"decryptionProfileUid":"n"})").status == Status::Ok);
    put_stores(system_with(R"("decodeFlag":"-f1","decryptionProfileUid":"p")"), "", R"({"protocol":"p25","uid":"p"})");
    CHECK(save(library, Store::Systems, kSystem, R"({"encForceKey":1})").status == Status::Ok);
    /* A new record is looked at as well. */
    CHECK(library->add(Store::Systems, record(kMark, "", R"({"decryptionProfileUid":"none"})")).status
          == Status::ProfileMissing);
    /* A profile that is not found in a store with a hole in it may be in there. */
    put_text(store_file(Store::Profiles), "[1]");
    CHECK(save(library, Store::Systems, kSystem, R"({"decryptionProfileUid":"none"})").status == Status::CannotRead);
}

void
check_entry_and_profile(Library* library) {
    const std::string profiles =
        profile("p25", "p25") + "," + profile("dmr", "dmr") + "," + profile("vendor", "mixed", "vendor");
    const auto entry = [](const std::string& more) { return R"({"entries":[{"uid":"e",)" + more + "}]}"; };
    put_stores(system_with(R"("decodeFlag":"-f1")"), list_with(""), profiles);
    const std::string own = R"("decryptionMode":"profile","decryptionProfileUid":)";
    const std::string of_system = std::string(R"("kind":"system","systemUid":")") + kSystem + "\",";
    CHECK(save(library, Store::ScanLists, "list", entry(own + R"("none","kind":"freq","protocol":"dmr")")).status
          == Status::ProfileMissing);
    check_mismatch(library, Store::ScanLists, "list", entry(own + R"("p25","kind":"freq","protocol":"dmr")"),
                   MessageId::TargetProfileProtocol);
    check_mismatch(library, Store::ScanLists, "list", entry(own + R"("vendor","kind":"freq","protocol":"dmr")"),
                   MessageId::TargetVendorProfile);
    check_mismatch(library, Store::ScanLists, "list", entry(of_system + own + "\"dmr\""),
                   MessageId::TargetProfileProtocol);
    /* An entry without keys of its own, or with another choice, may name what it likes. */
    CHECK(save(library, Store::ScanLists, "list", entry(own + R"("none","kind":"freq","protocol":"nfm")")).status
          == Status::Ok);
    CHECK(save(library, Store::ScanLists, "list",
               entry(R"("decryptionMode":"none","decryptionProfileUid":"none","kind":"freq","protocol":"dmr")"))
              .status
          == Status::Ok);
    CHECK(save(library, Store::ScanLists, "list", entry(of_system + own + "\"p25\"")).status == Status::Ok);
    /* The profile, and the system the entry names. */
    check_mismatch(library, Store::Profiles, "p25",
                   R"({"protocol":"dmr","compiled":{"decryptionProfileRef":"r2","decryptionProtocol":"dmr"}})",
                   MessageId::TargetProfileProtocol);
    check_mismatch(
        library, Store::Profiles, "p25",
        R"({"mode":"vendor","compiled":{"decryptionProfileRef":"r2","decryptionProtocol":"p25","decryptionSelectionMode":"vendor"}})",
        MessageId::TargetVendorProfile);
    CHECK(save(library, Store::Profiles, "p25", R"({"compiled":null})").status == Status::ProfileUnusable);
    CHECK(save(library, Store::Systems, kSystem, R"({"decodeFlag":"-fs"})").status == Status::Ok); /* a start says it */
    /* An entry that is switched off is not looked at until it is switched on. */
    put_stores("", list_with(""), profiles + R"(,{"protocol":"dmr","uid":"raw"})");
    const std::string off = own + R"("p25","enabled":false,"kind":"freq","protocol":"dmr")";
    CHECK(save(library, Store::ScanLists, "list", entry(off)).status == Status::Ok);
    CHECK(save(library, Store::Profiles, "p25", R"({"compiled":null})").status == Status::Ok);
    CHECK(save(library, Store::ScanLists, "list", entry(own + R"("p25","enabled":true,"kind":"freq","protocol":"p25")"))
              .status
          == Status::ProfileUnusable);
    CHECK(save(library, Store::ScanLists, "list", entry(own + R"("raw","kind":"freq","protocol":"dmr")")).status
          == Status::ProfileUnusable);
    put_stores("", list_with("{" + own + R"("raw","kind":"freq","protocol":"dmr","uid":"e"})"),
               R"({"protocol":"dmr","uid":"raw"})");
    CHECK(save(library, Store::ScanLists, "list", entry(own + R"("raw","dwellMs":7,"kind":"freq","protocol":"dmr")"))
              .status
          == Status::Ok);
    /* Nobody can tell what a system decodes that may be in a hole. */
    put_stores("1", list_with(""), profiles);
    CHECK(save(library, Store::ScanLists, "list", entry(of_system + own + "\"p25\"")).status == Status::CannotRead);
    put_stores("", list_with(""), profiles);
    CHECK(save(library, Store::ScanLists, "list", entry(of_system + own + "\"p25\"")).status == Status::Ok);
    /* Another entry beside one that was wrong already. */
    put_stores("", list_with("{" + own + R"("none","kind":"freq","protocol":"dmr","uid":"e"})"), profiles);
    CHECK(save(library, Store::ScanLists, "list",
               R"({"entries":[{"uid":"f"},{"uid":"e",)" + own + R"("none","kind":"freq","protocol":"dmr"}]})")
              .status
          == Status::Ok);
    /* Nobody can tell what a list in a hole names. */
    put_text(store_file(Store::ScanLists), "[1]");
    CHECK(save(library, Store::Profiles, "p25",
               R"({"protocol":"dmr","compiled":{"decryptionProfileRef":"r2","decryptionProtocol":"dmr"}})")
              .status
          == Status::CannotRead);
}

/* A profile and what names it change at the same time, in both orders. */
void
check_profile_races(const Peer& peer, Library* library) {
    const std::string to_dmr =
        R"({"protocol":"dmr","compiled":{"decryptionProfileRef":"r2","decryptionProtocol":"dmr"}})";
    const std::string name_it = R"({"decryptionProfileUid":"p"})";
    const auto fresh = [&]() {
        put_stores(system_with(R"("decodeFlag":"-f1")"), list_with(""), profile("p", "p25"));
        CHECK(library->load() == Status::Ok);
    };
    fresh();
    CHECK(
        change_while([&]() { return library->save(Store::Systems, library->rows(Store::Systems)[0], fields(name_it)); },
                     [&]() { CHECK(peer.save(Store::Profiles, "p", to_dmr) == Status::Ok); })
            .status
        == Status::ProfileMismatch);
    fresh();
    CHECK(change_while(
              [&]() { return library->save(Store::Profiles, library->rows(Store::Profiles)[0], fields(to_dmr)); },
              [&]() { CHECK(peer.save(Store::Systems, kSystem, name_it) == Status::Ok); })
              .status
          == Status::ProfileMismatch);
    fresh();
    CHECK(
        change_while([&]() { return library->save(Store::Systems, library->rows(Store::Systems)[0], fields(name_it)); },
                     [&]() { CHECK(peer.remove(Store::Profiles, "p") == Status::Ok); })
            .status
        == Status::ProfileMissing);
    fresh();
    CHECK(change_while([&]() { return library->remove(Store::Profiles, library->rows(Store::Profiles)[0]); },
                       [&]() { CHECK(peer.save(Store::Systems, kSystem, name_it) == Status::Ok); })
              .status
          == Status::InUse);
    CHECK(!on_disk(Store::Profiles, "p").empty());
    /* And for an entry, whose system changes. */
    const std::string entry = std::string(R"({"entries":[{"uid":"e","kind":"system","systemUid":")") + kSystem
                              + R"(","decryptionMode":"profile","decryptionProfileUid":"p"}]})";
    fresh();
    CHECK(change_while(
              [&]() { return library->save(Store::ScanLists, library->rows(Store::ScanLists)[0], fields(entry)); },
              [&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"decodeFlag":"-fs"})") == Status::Ok); })
              .status
          == Status::ProfileMismatch);
}

/* ---- Files ---- */

std::string
import_file(const std::string& name) {
    return at("imports") + "/" + name;
}

/* A path of this machine, which can have any character in it. */
Text
path_text(const std::string& path) {
    return dsd_session::from_c_text(path);
}

PickedFile
pick(const std::string& path) {
    return dsd_library::pick_file(path_text(path));
}

/* The edit that names @p path in the field @p key. */
Fields
naming(const char16_t* key, const std::string& path) {
    Fields out;
    out[key] = dsd_library::text_json(path_text(path));
    return out;
}

/* Whether @p saved says that the files of @p keys are others now. */
bool
says_changed(const Saved& saved, const std::vector<std::string>& keys) {
    return saved.status == Status::FileChanged && keys_of(saved.clashes) == keys && !saved.clashes[0].shown;
}

void
check_files_of_a_system(const Peer& peer, Library* library) {
    const std::string path = import_file("list.csv");
    const auto fresh = [&]() {
        put_stores(system_with(""), list_with(""), profile("p", "p25"));
        put_text(path, "one");
        CHECK(library->load() == Status::Ok);
        return library->rows(Store::Systems)[0];
    };
    for (const char16_t* const key :
         {u"chanCsvPath", u"groupCsvPath", u"keyCsvPath", u"p25BandplanCsvPath", u"srcCsvPath"}) {
        const Fields edit = naming(key, path);
        const std::vector<std::string> keys = {narrow(key)};
        Row opened = fresh();
        CHECK(says_changed(library->save(Store::Systems, opened, edit), keys)); /* nobody picked it */
        PickedFile picked = pick(path);
        /* Another one of the same name, made while the first is there so that it is one of its own; one that was written
           to; and none. */
        put_text(path + ".new", "two");
        CHECK(dsd_replace_file_with_temp((path + ".new").c_str(), path.c_str()) == 0);
        CHECK(says_changed(library->save(Store::Systems, opened, edit, {picked}), keys));
        picked = pick(path);
        put_text(path, "longer");
        CHECK(says_changed(library->save(Store::Systems, opened, edit, {picked}), keys));
        picked = pick(path);
        CHECK(dsd_remove_file(path.c_str()) == 0);
        CHECK(says_changed(library->save(Store::Systems, opened, edit, {picked}), keys));
        CHECK(says_changed(library->save(Store::Systems, opened, edit, {pick(path)}), keys));
        CHECK(text_at(store_file(Store::Systems)) == "[" + system_with("") + "]");
        /* Between the look at it and the save. */
        opened = fresh();
        picked = pick(path);
        CHECK(says_changed(change_while([&]() { return library->save(Store::Systems, opened, edit, {picked}); },
                                        [&]() { put_text(path, "other"); }),
                           keys));
        picked = pick(path);
        CHECK(library->save(Store::Systems, opened, edit, {picked}).status == Status::Ok);
        /* What it names already is not asked for again. */
        put_text(path, "learned another name");
        CHECK(library->save(Store::Systems, *library->find(Store::Systems, wide(kSystem)), fields(R"({"name":"n"})"))
                  .status
              == Status::Ok);
    }
    /* A file of the user's own is the user's own. */
    CHECK(library->save(Store::Systems, fresh(), naming(u"srcCsvPath", at("nowhere.csv"))).status == Status::Ok);
    /* Removed by the other program at the same time, in both orders. */
    const Row opened = fresh();
    const PickedFile picked = pick(path);
    CHECK(says_changed(
        change_while([&]() { return library->save(Store::Systems, opened, naming(u"groupCsvPath", path), {picked}); },
                     [&]() { CHECK(peer.ask("remove-file", Store::Systems, path, "{}") == Status::Ok); }),
        {"groupCsvPath"}));
}

void
check_files_of_the_others(Library* library) {
    const std::string path = import_file("list.csv");
    const std::string made = at("library") + "/decryption/made.csv";
    put_stores("", list_with(""), profile("p", "p25"));
    put_text(path, "one");
    put_text(made, "one");
    CHECK(library->load() == Status::Ok);
    Fields targets = naming(u"targetsCsvPath", path);
    targets[u"targetSource"] = fields(R"({"v":"csv"})").at(u"v");
    CHECK(
        says_changed(library->save(Store::ScanLists, library->rows(Store::ScanLists)[0], targets), {"targetsCsvPath"}));
    CHECK(library->save(Store::ScanLists, library->rows(Store::ScanLists)[0], targets, {pick(path)}).status
          == Status::Ok);
    /* One that the list had while it ran from its entries is new to it. */
    const std::string idle = object(naming(u"targetsCsvPath", path)).insert(1, R"("uid":"list",)");
    put_text(store_file(Store::ScanLists), "[" + idle + "]");
    CHECK(library->load() == Status::Ok);
    CHECK(
        says_changed(library->save(Store::ScanLists, library->rows(Store::ScanLists)[0], targets), {"targetsCsvPath"}));
    CHECK(says_changed(library->add(Store::ScanLists, record(kMark, "new", object(naming(u"srcCsvPath", path)))),
                       {"srcCsvPath"}));
    for (const char16_t* const key : {u"legacyCsvPath", u"mappingCsvPath", u"vendorCsvPath"}) {
        CHECK(says_changed(library->save(Store::Profiles, library->rows(Store::Profiles)[0], naming(key, path)),
                           {narrow(key)}));
    }
    /* The files made for a profile are in the library itself. */
    Fields form = dsd_library::members_of(library->rows(Store::Profiles)[0].fields.at(u"compiled"));
    form[u"keysHexCsvPath"] = dsd_library::text_json(path_text(made));
    Fields compiled;
    compiled[u"compiled"] = dsd_library::object_json(form);
    CHECK(says_changed(library->save(Store::Profiles, library->rows(Store::Profiles)[0], compiled), {"compiled"}));
    CHECK(library->save(Store::Profiles, library->rows(Store::Profiles)[0], compiled, {pick(made)}).status
          == Status::Ok);
    CHECK(dsd_remove_file(made.c_str()) == 0);
}

/* ---- A file goes ---- */

/* A site and a scan list that name @p path, the site also without its site name to be told from. */
void
put_naming(const std::string& path) {
    const std::string text = narrow(Text()) + object(naming(u"v", path)).substr(5);
    const std::string value = text.substr(0, text.size() - 1);
    put_stores(
        system_with(R"("chanCsvPath":"/c","groupCsvPath":)" + value + R"(,"rrSid":1,"rrSiteId":2,"siteName":"a")"),
        R"({"uid":"list","srcCsvPath":)" + value + R"(,"targetSource":"csv","targetsCsvPath":)" + value + "}",
        profile("p", "p25"));
    put_text(path, "one");
    put_text(path + ".rr", "from");
}

/* Whether a record names a file that is not there: the one thing that must never be. */
bool
names_what_is_gone(const std::string& path) {
    const std::string value = object(naming(u"v", path)).substr(5);
    const std::string all = text_at(store_file(Store::Systems)) + text_at(store_file(Store::ScanLists));
    return !is_there(path) && all.find(value.substr(0, value.size() - 1)) != std::string::npos;
}

void
check_removed(const std::string& path) {
    CHECK(!is_there(path) && !is_there(path + ".rr"));
    CHECK(stored_value(Store::Systems, kSystem, "groupCsvPath") == "\"\"");
    CHECK(stored_value(Store::Systems, kSystem, "chanCsvPath") == "\"/c\"");
    CHECK(stored_value(Store::ScanLists, "list", "targetsCsvPath") == "\"\"");
    CHECK(stored_value(Store::ScanLists, "list", "srcCsvPath") == "\"\"");
    CHECK(stored_value(Store::ScanLists, "list", "isDraft") == "true");
}

void
check_kept(const std::string& path) {
    CHECK(is_there(path) && is_there(path + ".rr"));
    CHECK(stored_value(Store::Systems, kSystem, "groupCsvPath") != "\"\"");
    CHECK(stored_value(Store::ScanLists, "list", "targetsCsvPath") != "\"\"");
}

void
check_file_in_use(const Peer& peer, Library* library, const std::string& path) {
    const PickedFile picked = pick(path);
    CHECK(library->load() == Status::Ok);
    CHECK(
        library->save(Store::Profiles, *library->find(Store::Profiles, u"p"), naming(u"mappingCsvPath", path), {picked})
            .status
        == Status::Ok);
    CHECK(library->remove_file(picked, true).status == Status::InUse);
    CHECK(library->save(Store::Profiles, *library->find(Store::Profiles, u"p"), naming(u"mappingCsvPath", "")).status
          == Status::Ok);
    /* In the arguments a vendor profile adds to a start, and there alone. */
    const std::string whole = text_at(store_file(Store::Profiles));
    Fields form = dsd_library::members_of(library->find(Store::Profiles, u"p")->fields.at(u"compiled"));
    const auto option = dsd_library::text_json(u"--dmr-vertex-ks-csv");
    const auto file = dsd_library::text_json(path_text(path));
    const auto joined = dsd_library::text_json(u"--dmr-vertex-ks-csv=" + path_text(path));
    const auto elsewhere = dsd_library::text_json(u"/elsewhere.csv");
    /* The decoder takes the last of several, and one that is written in one with the option. */
    for (const auto& arguments : std::vector<std::vector<dsd_library::Json>>{
             {option, file}, {option, elsewhere, option, file}, {option, elsewhere, joined}}) {
        form[u"decryptionVendorArgs"] = dsd_library::list_json(arguments);
        Fields compiled;
        compiled[u"compiled"] = dsd_library::object_json(form);
        CHECK(library->save(Store::Profiles, *library->find(Store::Profiles, u"p"), compiled, {picked}).status
              == Status::Ok);
        CHECK(library->remove_file(picked, true).status == Status::InUse);
        put_text(store_file(Store::Profiles), whole);
        CHECK(library->load() == Status::Ok);
    }
    /* Whether two paths are one file cannot be told. */
    const std::string lists = text_at(store_file(Store::ScanLists));
    put_text(store_file(Store::ScanLists), "[{\"srcCsvPath\":\"/\",\"uid\":\"list\"}]");
    library_folder_fail_same_file(1);
    CHECK(library->remove_file(picked, true).status == Status::InUse);
    library_folder_fail_same_file(0);
    put_text(store_file(Store::ScanLists), lists);
    /* The other program's session, and one that has not said yet what it uses. */
    (void)peer.ask("use", Store::Systems, path, "");
    CHECK(library->remove_file(picked, true).status == Status::InUse);
    CHECK(std::string(dsd_managed_refusal()) == "in use by the desktop window");
    (void)peer.ask("end-session", Store::Systems, "", "");
    (void)peer.ask("begin-session", Store::Systems, "", "");
    CHECK(library->remove_file(picked, true).status == Status::InUse);
    (void)peer.ask("end-session", Store::Systems, "", "");
    /* This program's own. */
    dsd_managed_session_begin();
    CHECK(dsd_managed_use(path.c_str()) == 1 && dsd_managed_session_narrow() == 0);
    CHECK(library->remove_file(picked, true).status == Status::InUse);
    CHECK(std::string(dsd_managed_refusal()) == "in use by the terminal program");
    dsd_managed_session_end();
    check_kept(path);
}

/* ---- The part that is stopped ---- */

constexpr const char* kGoing = "going.csv";

int
remove_until(const std::string& word) {
    const int last = std::stoi(word);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Steps steps([last](FileStep /*step*/, int number) {
        if (number == last) {
            std::_Exit(kStopped);
        }
        return StepFate::Go;
    });
    CHECK(library.remove_file(pick(import_file(kGoing)), true).status == Status::Ok);
    return 0;
}

} // namespace

int
profiles() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    check_system_and_profile(&library);
    check_entry_and_profile(&library);
    check_profile_races(peer, &library);
    return 0;
}

/* A profile goes only when nobody uses it, as the window has it today. */
int
profile_removal() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto try_with = [&](const std::string& systems, const std::string& lists) {
        put_stores(systems, lists, profile("p", "p25"));
        const Status status = remove(&library, Store::Profiles, "p").status;
        CHECK((status == Status::Ok) == on_disk(Store::Profiles, "p").empty());
        CHECK(status != Status::InUse || std::string(dsd_managed_refusal()).empty());
        return status;
    };
    const auto entry = [](const std::string& more) {
        return list_with(R"({"uid":"e","decryptionProfileUid":"p",)" + more + "}");
    };
    CHECK(try_with("", "") == Status::Ok);
    CHECK(try_with(system_with(R"("decryptionProfileUid":"p")"), "") == Status::InUse);
    CHECK(try_with("", entry(R"("kind":"freq","protocol":"p25")")) == Status::InUse); /* whatever it chooses now */
    CHECK(try_with("", entry(R"("kind":"freq","protocol":"nfm","decryptionMode":"profile")")) == Status::Ok);
    CHECK(try_with("", entry(R"("kind":"system","systemUid":"gone")")) == Status::InUse);
    CHECK(try_with("", entry(R"("enabled":false,"kind":"freq","protocol":"p25")")) == Status::InUse);
    const std::string of_system = std::string(R"("kind":"system","systemUid":")") + kSystem + "\"";
    CHECK(try_with(system_with(R"("decodeFlag":"-ft")"), entry(of_system)) == Status::InUse);
    CHECK(try_with(system_with(R"("decodeFlag":"-fA")"), entry(of_system)) == Status::Ok);
    CHECK(try_with("1", "") == Status::CannotRead && try_with("", "1") == Status::CannotRead);

    /* Sessions, by the profile and by a file that was made for it. */
    const std::string made_dir = at("library") + "/decryption/p";
    CHECK(dsd_mkdir(made_dir.c_str(), 0700) == 0);
    put_text(made_dir + "/keys.csv", "one");
    put_stores("", "", profile("p", "p25") + "," + profile("q", "p25"));
    for (const std::string& used : {std::string(DSD_MANAGED_PROFILE "p"), made_dir + "/keys.csv"}) {
        (void)peer.ask("use", Store::Systems, used, "");
        CHECK(remove(&library, Store::Profiles, "p").status == Status::InUse);
        CHECK(std::string(dsd_managed_refusal()) == "in use by the desktop window");
        CHECK(remove(&library, Store::Profiles, "q").status == Status::Ok);
        CHECK(library.add(Store::Profiles, record(kMark, "q", profile("q", "p25"))).status == Status::Ok);
        (void)peer.ask("end-session", Store::Systems, "", "");
    }
    /* A session knows it by the reference it began with, which may be an earlier one by now. */
    CHECK(save(&library, Store::Profiles, "p", R"({"pastRuntimeRefs":["r8",9],"runtimeRef":"r10"})").status
          == Status::Ok);
    for (const char* const reference : {"r8", "9", "r10", "r1"}) { /* the last in the compiled form */
        (void)peer.ask("use", Store::Systems, std::string(DSD_MANAGED_PROFILE) + reference, "");
        CHECK(remove(&library, Store::Profiles, "p").status == Status::InUse);
        (void)peer.ask("end-session", Store::Systems, "", "");
    }
    dsd_managed_session_begin();
    CHECK(dsd_managed_use_profile("p") == 1 && dsd_managed_session_narrow() == 0);
    CHECK(remove(&library, Store::Profiles, "p").status == Status::InUse);
    dsd_managed_session_end();
    CHECK(remove(&library, Store::Profiles, "p").status == Status::Ok);
    CHECK(is_there(made_dir + "/keys.csv")); /* the caller's to remove */
    library_folder_empty(made_dir.c_str());
    return 0;
}

int
files() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    check_files_of_a_system(peer, &library);
    check_files_of_the_others(&library);
    return 0;
}

int
attached_list() {
    const std::string path = import_file("list.csv");
    const std::string started = R"("decodeFlag":"-f1","freqMhz":"450.1","host":"h","port":1,"rrSid":1,"rrSiteId":2,)"
                                R"("sourceType":"rtltcp")";
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto fresh = [&]() {
        put_stores(system_with(started), "", "");
        put_text(path, "one");
        CHECK(library.load() == Status::Ok);
        return library.rows(Store::Systems)[0];
    };

    struct Edit {
        const char* draft;
        /* The field that keeps the list from being attached; empty when it is. */
        const char* key;
    };

    const Edit edits[] = {{R"({"freqMhz":"451.1"})", "freqMhz"},
                          {R"({"freqMhz":"450.1000"})", ""},
                          {R"({"freqMhz":""})", "freqMhz"},
                          {R"({"decodeFlag":"-ft"})", "decodeFlag"},
                          {R"({"chanCsvPath":"/c"})", "chanCsvPath"},
                          {R"({"groupCsvPath":"/c"})", "groupCsvPath"},
                          {R"({"keyCsvPath":"/c"})", "keyCsvPath"},
                          {R"({"keyCsvHex":true})", "keyCsvHex"},
                          {R"({"p25BandplanCsvPath":"/c"})", "p25BandplanCsvPath"},
                          {R"({"srcCsvPath":"/c"})", "srcCsvPath"},
                          {R"({"rrSid":3})", "rrSid"},
                          {R"({"rrSiteId":3})", "rrSiteId"},
                          {R"({"host":"i"})", "sourceType"},
                          {R"({"sourceType":"usb"})", "sourceType"},
                          {R"({"name":"n","gainDb":7})", ""}};
    for (const Edit& edit : edits) {
        const std::string key = edit.key;
        for (const bool at_once : {false, true}) {
            const Row row = fresh();
            const PickedFile list = pick(path);
            const auto other = [&]() { CHECK(peer.save(Store::Systems, kSystem, edit.draft) == Status::Ok); };
            const auto attach = [&]() { return library.attach_list(row, list); };
            if (!at_once) {
                other();
            }
            const Saved saved = at_once ? change_while(attach, other) : attach();
            CHECK(saved.status == (key.empty() ? Status::Ok : Status::Clash));
            CHECK(keys_of(saved.clashes) == (key.empty() ? std::vector<std::string>() : std::vector<std::string>{key}));
            const bool named = stored_value(Store::Systems, kSystem, "groupCsvPath")
                               == object(naming(u"v", path)).substr(5, object(naming(u"v", path)).size() - 6);
            CHECK(named == key.empty());
            CHECK(is_there(path)); /* it stays among the imports either way */
        }
    }
    const Row row = fresh();
    const PickedFile list = pick(path);
    CHECK(library.attach_list(record(kOtherMark, kSystem, object(row.fields)), list).status == Status::OtherLibrary);
    CHECK(library.attach_list(row, PickedFile()).status == Status::Failed);
    put_text(path, "another");
    CHECK(says_changed(library.attach_list(row, list), {"groupCsvPath"}));
    CHECK(peer.remove(Store::Systems, kSystem) == Status::Ok);
    CHECK(library.attach_list(row, pick(path)).status == Status::Deleted);
    return 0;
}

int
removed_file() {
    const std::string path = import_file("list.csv");
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    put_naming(path);
    check_file_in_use(peer, &library, path);

    /* The systems lose the site that came with it, or only their list. */
    CHECK(library.remove_file(pick(path), false).status == Status::Ok);
    check_removed(path);
    CHECK(stored_value(Store::Systems, kSystem, "rrSid") == "1");
    put_naming(path);
    CHECK(library.remove_file(pick(path), true).status == Status::Ok);
    check_removed(path);
    CHECK(stored_value(Store::Systems, kSystem, "rrSid") == "0");
    CHECK(stored_value(Store::Systems, kSystem, "siteName") == "\"\"");
    CHECK(library.find(Store::Systems, wide(kSystem))->fields == fields(on_disk(Store::Systems, kSystem)));
    /* What a list that runs from its entries once ran from is nothing to it: it is no draft then. */
    const std::string idle = object(naming(u"targetsCsvPath", path)).insert(1, R"("srcCsvPath":"/s","uid":"list",)");
    put_text(path, "one");
    put_text(store_file(Store::ScanLists), "[" + idle + "]");
    CHECK(library.remove_file(pick(path), true).status == Status::Ok);
    CHECK(stored_value(Store::ScanLists, "list", "isDraft").empty() && !is_there(path));
    /* A channel map always came with one. */
    put_stores(
        system_with(object(naming(u"chanCsvPath", path)).substr(1, object(naming(u"chanCsvPath", path)).size() - 2)
                    + R"(,"rrSid":1,"rrSiteId":2)"),
        "", "");
    put_text(path, "one");
    CHECK(library.remove_file(pick(path), false).status == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "rrSid") == "0");

    /* Another file since it was chosen, and none, where one was. */
    put_naming(path);
    PickedFile picked = pick(path);
    put_text(path, "imported again");
    CHECK(library.remove_file(picked, true).status == Status::FileChanged);
    check_kept(path);
    CHECK(change_while([&]() { return library.remove_file(pick(path), true); }, [&]() { put_text(path, "and again"); })
              .status
          == Status::FileChanged);
    check_kept(path);
    CHECK(dsd_remove_file(path.c_str()) == 0);
    CHECK(library.remove_file(picked, true).status == Status::FileChanged);
    /* That it is gone already is no reason to go on naming it. */
    CHECK(library.remove_file(pick(path), true).status == Status::Ok);
    check_removed(path);

    /* A store with a hole in it may name it there. */
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        put_naming(path);
        put_text(store_file(store), "[1]");
        CHECK(library.remove_file(pick(path), true).status == Status::CannotRead);
        CHECK(is_there(path));
    }
    /* Nothing but an imported file. */
    put_naming(path);
    for (const std::string& other : {store_file(Store::Systems), at("library.lock"), at("imports"), at("imports/sub"),
                                     at("nowhere.csv"), std::string()}) {
        CHECK(library.remove_file(pick(other), true).status != Status::Ok);
    }
    CHECK(is_there(store_file(Store::Systems)) && is_there(at("imports/sub")));
    std::string said;
    dsd_neo_log_set_tap(
        [](dsd_neo_log_level_t, const char* text, void* ctx) { *static_cast<std::string*>(ctx) += text; }, &said);
    CHECK(library.remove_file(pick(at("nowhere.csv")), true).status == Status::Failed);
    dsd_neo_log_set_tap([](dsd_neo_log_level_t, const char*, void*) {}, nullptr);
    CHECK(!said.empty() && said.find("nowhere") == std::string::npos);

    /* Named by the other program at the same time: it is let go of there too. The other order is in FILES. */
    put_stores(system_with(""), "", "");
    CHECK(change_while([&]() { return library.remove_file(pick(path), true); },
                       [&]() {
                           CHECK(peer.ask("name-file", Store::Systems, kSystem, object(naming(u"groupCsvPath", path)))
                                 == Status::Ok);
                       })
              .status
          == Status::Ok);
    CHECK(!is_there(path) && stored_value(Store::Systems, kSystem, "groupCsvPath") == "\"\"");
    return 0;
}

/* Stopped or failing at any step, no record names a file that is gone, and doing it again finishes it. */
int
removed_file_stops() {
    const std::string path = import_file(kGoing);
    make_library();
    int number = 0;
    int stopped = 0;
    do {
        put_naming(path);
        stopped = run_part("remove-until", std::to_string(number++));
        CHECK(stopped == 0 || stopped == kStopped);
        CHECK(!names_what_is_gone(path));
        CHECK(is_there(path + ".rr") || !is_there(path));
        CHECK(run_part("remove-until", "-1") == 0);
        check_removed(path);
    } while (stopped != 0);
    CHECK(number > 15);

    share();
    int count = 0;
    for (number = 0; number <= count; ++number) {
        put_naming(path);
        Library library(kPatientMs);
        CHECK(library.load() == Status::Ok);
        Saved saved;
        {
            const Steps steps([number](FileStep step, int at) {
                errno = EIO;
                return at != number ? StepFate::Go : step == FileStep::Close ? StepFate::DoneButFails : StepFate::Fail;
            });
            saved = library.remove_file(pick(path), true);
            count = Steps::count();
        }
        CHECK(!names_what_is_gone(path));
        CHECK((saved.status == Status::Ok) == (!is_there(path) && !is_there(path + ".rr")));
        CHECK(files_named(".tmp.") == 0);
        CHECK(library.remove_file(pick(path), true).status == Status::Ok);
        check_removed(path);
    }
    return 0;
}

/* ---- Several records with one save ---- */

static std::vector<Row>
two(const Row& first, const Row& second) {
    std::vector<Row> out(1, first);
    out.push_back(second);
    return out;
}

int
added_together() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const std::string path = import_file("a.csv");
    std::vector<Text> uids;
    const auto drafts = [&path](const std::string& second) {
        return two(record(kMark, "", object(naming(u"groupCsvPath", path))), record(kMark, "", second));
    };
    const auto picked = [&path]() { return std::vector<PickedFile>(1, pick(path)); };
    const auto stored = [&]() { return library.rows(Store::Systems).size(); };
    put_stores(system_with(""), "", profile("p", "p25"));
    put_text(path, "one");
    int saves = 0;
    {
        const Steps steps([&saves](FileStep step, int /*number*/) {
            saves += step == FileStep::Replace ? 1 : 0;
            return StepFate::Go;
        });
        CHECK(library.add(Store::Systems, drafts(R"({"name":"two"})"), picked(), nullptr, &uids).status == Status::Ok);
    }
    CHECK(saves == 1 && stored() == 3 && uids.size() == 2 && uids[0] != uids[1]);
    CHECK(library.rows(Store::Systems)[1].uid == uids[0] && library.rows(Store::Systems)[2].uid == uids[1]);
    CHECK(stored_value(Store::Systems, narrow(uids[1]), "name") == "\"two\"");
    /* One that is refused keeps the others out, whichever it is. */
    const auto refused = [&](const std::vector<Row>& rows, const std::vector<PickedFile>& files, std::size_t which) {
        const std::string before = text_at(store_file(Store::Systems));
        const Saved saved = library.add(Store::Systems, rows, files, nullptr, &uids);
        CHECK(text_at(store_file(Store::Systems)) == before && uids.size() == rows.size());
        CHECK(saved.uid == uids[which]);
        return saved.status;
    };
    CHECK(refused(drafts(R"({"decryptionProfileUid":"none"})"), picked(), 1) == Status::ProfileMissing);
    CHECK(refused(drafts(R"({"decryptionProfileUid":"p","decodeFlag":"-fs"})"), picked(), 1)
          == Status::ProfileMismatch);
    CHECK(refused(drafts("{}"), {}, 0) == Status::FileChanged);
    std::vector<Row> same = drafts("{}");
    same[1].uid = wide(kSystem);
    CHECK(refused(same, picked(), 1) == Status::Clash);
    same = two(record(kMark, kSecond, "{}"), record(kMark, kSecond, "{}"));
    CHECK(refused(same, {}, 1) == Status::Clash);
    same = two(record(kMark, "", "{}"), record(kOtherMark, "", "{}"));
    CHECK(library.add(Store::Systems, same, {}, nullptr, nullptr).status == Status::OtherLibrary);
    CHECK(library.add(Store::Settings, same, {}, nullptr, nullptr).status == Status::Failed);
    CHECK(library.add(Store::Systems, std::vector<Row>(), {}, nullptr, nullptr).status == Status::Ok);
    /* The entries of two new lists with the same ids. */
    const std::vector<Row> lists =
        two(record(kMark, "l1", R"({"entries":[{"uid":"e"}]})"), record(kMark, "l2", R"({"entries":[{"uid":"e"}]})"));
    CHECK(library.add(Store::ScanLists, lists, {}, nullptr, nullptr).status == Status::Ok);
    CHECK(stored_value(Store::ScanLists, "l1", "entries").find("\"e\"") != std::string::npos);
    CHECK(stored_value(Store::ScanLists, "l2", "entries").find("\"e\"") == std::string::npos);
    /* What the caller has to have so is asked at every try, on what is stored then. */
    int asked = 0;
    const Library::Check check = [&asked](const Library& now) {
        asked += 1;
        const Row* const lead = now.find(Store::Systems, wide(kSystem));
        return lead != nullptr && lead->fields.count(u"name") == 0;
    };
    const std::size_t before = stored();
    CHECK(library.add(Store::Systems, drafts("{}"), picked(), check, nullptr).status == Status::Ok && asked == 1);
    const Saved saved =
        change_while([&]() { return library.add(Store::Systems, drafts("{}"), picked(), check, nullptr); },
                     [&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"name":"other"})") == Status::Ok); });
    CHECK(saved.status == Status::Clash && saved.clashes.empty() && asked > 2 && stored() == before + 2);
    /* Nothing of them is left when the save fails. */
    {
        const Steps steps([](FileStep step, int /*number*/) {
            errno = EIO;
            return step == FileStep::Replace ? StepFate::Fail : StepFate::Go;
        });
        CHECK(library.add(Store::Systems, drafts("{}"), picked(), nullptr, nullptr).status == Status::Failed);
    }
    CHECK(library.load() == Status::Ok && stored() == before + 2);
    return 0;
}

/* ---- What a start says ---- */

int
pins() {
    make_library();
    const Peer peer;
    put_stores(system_with(""), list_with(""), "");
    share();
    Library library(kPatientMs);
    const auto pin = [](const char16_t* kind, const Text& uid) {
        StoredPin out;
        out.kind = kind;
        out.uid = uid;
        return out;
    };
    const auto pinned = [&]() { return stored_value(Store::Settings, "", "listen/pinned"); };
    CHECK(library.pin(kMark, pin(u"system", u"{0A0B0C0D-0000-4000-8000-000000000001}")).status == Status::Ok);
    CHECK(library.pin(kMark, pin(u"scan", u"list")).status == Status::Ok);
    CHECK(library.pin(kMark, pin(u"search", u"")).status == Status::Ok);
    CHECK(pinned()
          == std::string(R"("[{\"kind\":\"system\",\"uid\":\")") + kSystem
                 + R"(\"},{\"kind\":\"scan\",\"uid\":\"list\"},{\"kind\":\"search\",\"uid\":\"\"}]")");
    const std::string before = pinned();
    CHECK(library.pin(kMark, pin(u"scan", u"list")).status == Status::Ok);
    CHECK(library.pin(kMark, pin(u"scan", u"gone")).status == Status::Deleted);
    CHECK(library.pin(kMark, pin(u"site", wide(kSecond))).status == Status::Deleted);
    CHECK(library.pin(kMark, pin(u"other", u"list")).status == Status::Failed);
    CHECK(library.pin(kOtherMark, pin(u"explore", u"")).status == Status::OtherLibrary);
    CHECK(library.unpin(kOtherMark, pin(u"scan", u"list")).status == Status::OtherLibrary);
    CHECK(library.unpin(kMark, pin(u"scan", u"gone")).status == Status::Ok);
    CHECK(pinned() == before);
    /* On what is pinned now, not on what was loaded. */
    CHECK(peer.save(Store::Settings, "", R"({"listen/pinned":"[{\"kind\":\"explore\"}]"})") == Status::Ok);
    CHECK(library.pin(kMark, pin(u"site", wide(kSystem))).status == Status::Ok);
    CHECK(dsd_library::read_settings(library.rows(Store::Settings)[0].fields).pinned.size() == 2);
    CHECK(change_while([&]() { return library.unpin(kMark, pin(u"site", wide(kSystem))); },
                       [&]() {
                           CHECK(peer.save(Store::Settings, "", R"({"listen/pinned":"[{\"kind\":\"search\"}]"})")
                                 == Status::Ok);
                       })
              .status
          == Status::Ok);
    CHECK(pinned() == R"("[{\"kind\":\"search\"}]")");
    CHECK(library.unpin(kMark, pin(u"search", u"")).status == Status::Ok);
    CHECK(text_at(store_file(Store::Settings)) == "{}");

    /* No more than there is room for. */
    std::string lists;
    for (std::size_t i = 0; i <= dsd_library::kMostPins; ++i) {
        lists += (i == 0 ? "" : ",") + (R"({"uid":"n)" + std::to_string(i) + "\"}");
    }
    put_text(store_file(Store::ScanLists), "[" + lists + "]");
    for (std::size_t i = 0; i <= dsd_library::kMostPins; ++i) {
        const Status status = library.pin(kMark, pin(u"scan", wide("n" + std::to_string(i)))).status;
        CHECK(status == (i < dsd_library::kMostPins ? Status::Ok : Status::Full));
    }
    /* A list that is not found in a store with a hole in it may be in there. */
    CHECK(library.unpin(kMark, pin(u"scan", u"n0")).status == Status::Ok);
    put_text(store_file(Store::ScanLists), "[1]");
    CHECK(library.pin(kMark, pin(u"scan", u"n9")).status == Status::CannotRead);
    return 0;
}

int
heard_and_started() {
    make_library();
    const Peer peer;
    put_stores(system_with(R"("lastHeard":100,"name":"one")"), list_with(""), "");
    share();
    Library library(kPatientMs);
    const auto heard = [&]() { return stored_value(Store::Systems, kSystem, "lastHeard"); };
    CHECK(library.heard(Store::Systems, kMark, wide(kSystem), 200).status == Status::Ok && heard() == "200");
    CHECK(library.heard(Store::Systems, kMark, wide(kSystem), 150).status == Status::Ok && heard() == "200");
    CHECK(library.heard(Store::ScanLists, kMark, u"list", 7).status == Status::Ok);
    CHECK(stored_value(Store::ScanLists, "list", "lastHeard") == "7");
    CHECK(library.heard(Store::Systems, kMark, wide(kSecond), 300).status == Status::Deleted);
    CHECK(library.heard(Store::Systems, kOtherMark, wide(kSystem), 300).status == Status::OtherLibrary);
    CHECK(library.heard(Store::Profiles, kMark, u"p", 300).status == Status::Failed);
    CHECK(library.heard(Store::Settings, kMark, u"", 300).status == Status::Failed);
    /* The later one counts, whoever saves last. */
    CHECK(change_while(
              [&]() { return library.heard(Store::Systems, kMark, wide(kSystem), 300); },
              [&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"lastHeard":400,"name":"two"})") == Status::Ok); })
              .status
          == Status::Ok);
    CHECK(heard() == "400" && stored_value(Store::Systems, kSystem, "name") == "\"two\"");

    CHECK(library.last_started(kMark, u"scan", u"a", {u"b", u"c"}).status == Status::Ok);
    CHECK(
        text_at(store_file(Store::Settings))
        == R"({"listen/lastStartedCompanions":["b","c"],"listen/lastStartedKind":"scan","listen/lastStartedUid":"a"})");
    CHECK(library.last_started(kOtherMark, u"system", wide(kSystem), {}).status == Status::OtherLibrary);
    CHECK(change_while([&]() { return library.last_started(kMark, u"system", wide(kSystem), {}); },
                       [&]() {
                           CHECK(peer.save(Store::Settings, "", R"({"listen/lastStartedUid":"b","tuner/ppm":1})")
                                 == Status::Ok);
                       })
              .status
          == Status::Ok);
    CHECK(text_at(store_file(Store::Settings))
          == std::string(R"({"listen/lastStartedKind":"system","listen/lastStartedUid":")") + kSystem
                 + R"(","tuner/ppm":1})");
    return 0;
}

int
references_part(const std::string& name, const std::string& word) {
    return name == "remove-until" ? remove_until(word) : -1;
}

/* ---- The other program ---- */

bool
obey_reference(Library* library, const std::vector<std::string>& order, Status* answer) {
    const std::string& what = order[0];
    if (what == "use" || what == "begin-session") {
        dsd_managed_session_begin();
        CHECK(what != "use" || (dsd_managed_use(order[2].c_str()) == 1 && dsd_managed_session_narrow() == 0));
    } else if (what == "end-session") {
        dsd_managed_session_end();
    } else if (what == "remove-file") {
        *answer = library->remove_file(pick(order[2]), true).status;
    } else if (what == "name-file") {
        CHECK(library->load() == Status::Ok);
        const Fields draft = fields(order[3]);
        const Text path = dsd_library::text_of(dsd_library::value_of(draft.begin()->second));
        *answer = library
                      ->save(Store::Systems, *library->find(Store::Systems, wide(order[2])), draft,
                             {dsd_library::pick_file(path)})
                      .status;
    } else {
        return false;
    }
    return true;
}

} // namespace library_checks
