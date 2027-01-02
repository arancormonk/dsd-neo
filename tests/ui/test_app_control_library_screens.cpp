// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* What the screens of both programs ask of the library beyond a plain save. */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <iterator>
#include <string>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_merge.h"
#include "record_table.h"
#include "stored_json.h"
#include "stored_record_checks.h"

namespace library_checks {

using dsd_library::PickedFile;
using dsd_library::RecordEdit;
using dsd_library::RecordingProtection;
using dsd_library::SavedAll;
using dsd_library::UsedRecord;
using dsd_session::MessageId;

namespace {

constexpr const char* kThird = "0a0b0c0d-0000-4000-8000-000000000003";
constexpr const char* kFourth = "0a0b0c0d-0000-4000-8000-000000000004";
constexpr const char* kFifth = "0a0b0c0d-0000-4000-8000-000000000005";

std::string
system_called(const std::string& uid, const std::string& name) {
    return R"({"name":")" + name + R"(","uid":")" + uid + "\"}";
}

std::string
three_systems() {
    return system_called(kSystem, "one") + "," + system_called(kSecond, "two") + "," + system_called(kThird, "three");
}

RecordEdit
renamed(const Library& library, const std::string& uid) {
    return {*library.find(Store::Systems, wide(uid)), fields(R"({"name":"new"})")};
}

std::vector<Status>
statuses_of(const SavedAll& all) {
    std::vector<Status> out;
    std::transform(all.each.begin(), all.each.end(), std::back_inserter(out),
                   [](const Saved& saved) { return saved.status; });
    return out;
}

std::string
said(const Saved& saved, const std::string& name = "") {
    const dsd_session::Message message = dsd_library::library_said(saved, wide(name));
    return narrow(dsd_session::message_text(dsd_session::message_source(message.id), message.args));
}

} // namespace

/* Several records in one save: what does not go is left out and told, all else is in. */
int
saved_all() {
    make_library();
    put_stores(three_systems() + "," + system_called(kFourth, "four") + "," + system_called(kFifth, "five"), "", "");
    const Peer peer;
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    std::vector<RecordEdit> edits = {renamed(library, kSystem), renamed(library, kSecond), renamed(library, kThird),
                                     renamed(library, kFourth), renamed(library, kFifth)};
    edits[3].draft = naming(u"chanCsvPath", import_file("a.csv"));
    edits[4].draft = naming(u"chanCsvPath", in_temporary("own.csv")); /* the user's, outside of the programs' folders */
    CHECK(peer.save(Store::Systems, kSecond, R"({"name":"theirs"})") == Status::Ok);
    CHECK(peer.remove(Store::Systems, kThird) == Status::Ok);
    int writes = 0;
    SavedAll all;
    {
        const Steps steps([&writes](FileStep step, int /*number*/) {
            writes += step == FileStep::Replace ? 1 : 0;
            return StepFate::Go;
        });
        all = library.save_all(Store::Systems, edits);
    }
    CHECK(all.status == Status::Ok && writes == 1);
    CHECK(statuses_of(all)
          == std::vector<Status>({Status::Ok, Status::Clash, Status::Deleted, Status::FileChanged, Status::Ok}));
    CHECK(all.each[1].uid == wide(kSecond) && narrow(all.each[1].present.uid) == kSecond);
    CHECK(keys_of(all.each[3].clashes) == std::vector<std::string>({"chanCsvPath"}));
    CHECK(stored_value(Store::Systems, kSystem, "name") == "\"new\"");
    CHECK(stored_value(Store::Systems, kFifth, "chanCsvPath").find("own.csv") != std::string::npos);
    CHECK(stored_value(Store::Systems, kFourth, "chanCsvPath").empty());
    CHECK(stored_value(Store::Systems, kSecond, "name") == "\"theirs\"" && on_disk(Store::Systems, kThird).empty());

    /* What else has to be so, and nothing at all to do. */
    const std::string before = text_at(store_file(Store::Systems));
    std::vector<RecordEdit> one = {renamed(library, kSecond)};
    const auto has_profile = [](const Library& now) { return now.find(Store::Profiles, u"p") != nullptr; };
    all = library.save_all(Store::Systems, one, has_profile);
    CHECK(all.status == Status::Clash && all.each.empty() && text_at(store_file(Store::Systems)) == before);
    CHECK(library.save(Store::Systems, one[0].opened, one[0].draft, {}, has_profile).status == Status::Clash);
    CHECK(library.add(Store::Profiles, record(kMark, "p", profile("p", "p25"))).status == Status::Ok);
    CHECK(library.save(Store::Systems, one[0].opened, one[0].draft, {}, has_profile).status == Status::Ok);
    CHECK(library.save_all(Store::Systems, {}).status == Status::Ok);
    for (const Store store : {Store::Settings, Store::ScanLists, Store::Profiles}) {
        CHECK(library.save_all(store, one).status == Status::Failed
              && library.save_all(store, {}).status == Status::Failed);
    }
    one.push_back(one[0]);
    one[1].opened.mark = kOtherMark;
    CHECK(library.save_all(Store::Systems, one).status == Status::OtherLibrary);
    return 0;
}

/* After a clash the edit is said again on the record that is there now, and what the other program did stays. */
int
edited_again() {
    make_library();
    put_stores(system_with(R"("freqMhz":"851.0125","name":"one")"), "", "");
    const Peer peer;
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row opened = *library.find(Store::Systems, wide(kSystem));
    const Fields mine = fields(R"({"freqMhz":"853.5"})");
    CHECK(peer.save(Store::Systems, kSystem, R"({"freqMhz":"852.0","hangtime":"3"})") == Status::Ok);
    Saved saved = library.save(Store::Systems, opened, mine);
    CHECK(saved.status == Status::Clash && saved.present.mark == kMark && saved.present.uid == opened.uid);
    CHECK(narrow(dsd_library::read_system(saved.present.fields).freq_mhz) == "852.0");
    const Row asked = saved.present;
    CHECK(peer.save(Store::Systems, kSystem, R"({"freqMhz":"852.5"})") == Status::Ok);
    saved = library.save(Store::Systems, asked, mine);
    CHECK(saved.status == Status::Clash); /* it was another one that the user agreed to */
    CHECK(library.save(Store::Systems, saved.present, mine).status == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "freqMhz") == "\"853.5\"");
    CHECK(stored_value(Store::Systems, kSystem, "hangtime") == "\"3\"");
    /* Also what was to be removed. */
    saved = library.remove(Store::Systems, opened);
    CHECK(saved.status == Status::Clash && library.remove(Store::Systems, saved.present).status == Status::Ok);
    return 0;
}

/* A file that was picked for a field is looked at although the record names it already, with its import record. */
int
picked_for_field() {
    make_library();
    const std::string path = import_file("a.csv");
    put_text(path, "one\n");
    put_text(path + ".rr", kOwnRecord);
    share();
    Library library(kPatientMs);
    const Text key = u"groupCsvPath";
    const Fields draft = naming(key.c_str(), path);
    CHECK(library.add(Store::Systems, record(kMark, kSystem, object(draft)), {pick(path)}).status == Status::Ok);
    const Row opened = *library.find(Store::Systems, wide(kSystem));
    Fields with_name = draft;
    with_name[u"name"] = dsd_library::text_json(u"n");
    const auto save = [&](const Fields& what, const PickedFile& file) {
        return library.save(Store::Systems, opened, what, {file});
    };
    PickedFile any = dsd_library::pick_file(path_text(path));
    PickedFile keyed = dsd_library::pick_file(path_text(path), key);
    CHECK(save(draft, keyed).status == Status::Ok);
    /* Its record alone is another one. */
    put_text(path + ".rr", std::string(kOwnRecord) + "name = other\n");
    const Saved changed = save(draft, keyed);
    CHECK(changed.status == Status::FileChanged
          && keys_of(changed.clashes) == std::vector<std::string>({"groupCsvPath"}));
    CHECK(save(with_name, keyed).status == Status::FileChanged);
    CHECK(stored_value(Store::Systems, kSystem, "name").empty());
    /* The file alone. */
    keyed = dsd_library::pick_file(path_text(path), key);
    any = dsd_library::pick_file(path_text(path));
    put_text(path, "another\n");
    CHECK(save(with_name, keyed).status == Status::FileChanged);
    /* Without a field nobody picked it for this record anew, and this one was picked for another. */
    keyed.key = u"srcCsvPath";
    CHECK(save(draft, keyed).status == Status::Ok && save(with_name, any).status == Status::Ok);
    /* Nor does a pick without a field stand in for one that was made for it, or one of two that differ for both. */
    PickedFile late = dsd_library::pick_file(path_text(path), key);
    PickedFile late_any = dsd_library::pick_file(path_text(path));
    PickedFile early = late;
    early.mark = keyed.mark;
    const auto save_two = [&](const PickedFile& one, const PickedFile& two) {
        const Row now = *library.find(Store::Systems, wide(kSystem));
        return library.save(Store::Systems, now, draft, {one, two}).status;
    };
    CHECK(save_two(early, late_any) == Status::FileChanged && save_two(late, early) == Status::FileChanged);
    CHECK(save_two(late, late) == Status::Ok && save_two(late, any) == Status::Ok);
    CHECK(library.remove(Store::Systems, *library.find(Store::Systems, wide(kSystem))).status == Status::Ok);
    CHECK(library.add(Store::Systems, record(kMark, kSystem, object(draft)), {any}).status == Status::FileChanged);
    CHECK(library
              .add(Store::Systems, record(kMark, kSystem, object(draft)),
                   {dsd_library::pick_file(path_text(path), u"srcCsvPath")})
              .status
          == Status::FileChanged);
    CHECK(
        library
            .add(Store::Systems, record(kMark, kSystem, object(draft)), {dsd_library::pick_file(path_text(path), key)})
            .status
        == Status::Ok);
    return 0;
}

/* An import record that cannot be looked at is not one that is not there. */
int
picked_untold() {
    make_library();
    const std::string path = import_file("a.csv");
    put_text(path, "one\n");
    share();
    Library library(kPatientMs);
    const Row draft = record(kMark, kSystem, object(naming(u"groupCsvPath", path)));
    const PickedFile without = pick(path);
    CHECK(dsd_mkdir((path + ".rr").c_str(), 0700) == 0);
    CHECK(library.add(Store::Systems, draft, {without}).status == Status::FileChanged);
    const PickedFile untold = pick(path);
    CHECK(library.add(Store::Systems, draft, {untold}).status == Status::FileChanged);
    CHECK(dsd_rmdir((path + ".rr").c_str()) == 0);
    CHECK(library.add(Store::Systems, draft, {untold}).status == Status::FileChanged);
    CHECK(library.add(Store::Systems, draft, {without}).status == Status::Ok);
    return 0;
}

/* An add of which nobody knows whether it is in is said again. */
int
added_again() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::vector<Row> drafts = {record(kMark, kSystem, R"({"name":"one","port":"7"})"),
                                     record(kMark, kSecond, R"({"name":"two"})")};
    const auto none_yet = [](const Library& now) { return now.rows(Store::Systems).empty(); };
    std::vector<Text> uids;
    CHECK(library.add(Store::Systems, drafts, {}, none_yet, &uids).status == Status::Ok);
    const std::string before = text_at(store_file(Store::Systems));
    CHECK(library.add(Store::Systems, drafts, {}, none_yet, &uids).status == Status::Ok && uids.size() == 2);
    const Saved again = library.add(Store::Systems, drafts[0]);
    CHECK(again.status == Status::Ok && again.uid == drafts[0].uid);
    CHECK(text_at(store_file(Store::Systems)) == before);
    /* Another one with the id, or one of two that is not there, is no such thing. */
    Saved other = library.add(Store::Systems, record(kMark, kSystem, R"({"name":"other"})"));
    CHECK(other.status == Status::Clash && other.present.uid == drafts[0].uid);
    CHECK(said(other) == "It is in your list already, perhaps with other values.");
    /* Two of one id in the request are none of these, whether one is there or not. */
    for (const Row& twice : {drafts[0], record(kMark, kThird, "{}")}) {
        other = library.add(Store::Systems, {twice, twice}, {}, nullptr, &uids);
        CHECK(other.status == Status::Clash && other.uid == twice.uid && other.present.uid.empty());
        CHECK(said(other) == "It was not saved. The log says why.");
    }
    other = library.add(Store::Systems, {drafts[0], record(kMark, kThird, "{}")}, {}, nullptr, nullptr);
    CHECK(other.status == Status::Clash && text_at(store_file(Store::Systems)) == before);
    return 0;
}

/* A system that scan lists need goes once the user was told of each of them. */
int
needed_systems() {
    make_library();
    const auto entry = [](const std::string& uid, const std::string& more = "") {
        return R"({"kind":"system","systemUid":")" + uid + "\"" + more + ",\"uid\":\"e" + uid + "\"}";
    };
    const auto list = [](const std::string& uid, const std::string& name, const std::string& entries) {
        return R"({"entries":[)" + entries + R"(],"name":")" + name + R"(","uid":")" + uid + "\"}";
    };
    const std::string first = list("a", "First", entry(kSystem) + "," + entry(kSecond, R"(,"enabled":false)"));
    const std::string second = list("b", "Second", entry(kSystem));
    put_stores(three_systems(), first, "");
    const Peer peer;
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row system = *library.find(Store::Systems, wide(kSystem));
    Saved saved = library.remove(Store::Systems, system);
    CHECK(saved.status == Status::InUse && saved.used_by.empty() && saved.users.size() == 1);
    CHECK(saved.users[0].uid == u"a" && saved.users[0].name == u"First");
    CHECK(said(saved, "one")
          == "The scan list First uses one. It cannot start until one is taken out of it or switched off there.");
    /* Another one takes it up after the user agreed. */
    saved = change_while([&]() { return library.remove(Store::Systems, system, {u"a"}); },
                         [&]() { put_text(store_file(Store::ScanLists), "[" + first + "," + second + "]"); });
    CHECK(saved.status == Status::InUse && saved.users.size() == 2);
    CHECK(said(saved, "one")
          == "2 scan lists use one. They cannot start until one is taken out of them or switched off there.");
    CHECK(library.find(Store::Systems, system.uid) != nullptr);
    CHECK(library.remove(Store::Systems, system, {u"b", u"a", u"gone"}).status == Status::Ok);
    CHECK(narrow(dsd_library::read_scan_list(library.find(Store::ScanLists, u"b")->fields).entries.at(0).system_uid)
          == kSystem);
    /* Switched off, it stops no start. */
    CHECK(library.remove(Store::Systems, *library.find(Store::Systems, wide(kSecond))).status == Status::Ok);
    /* What a damaged store has is told as far as it goes; from one that cannot be read nobody can tell. */
    const Row third = *library.find(Store::Systems, wide(kThird));
    put_text(store_file(Store::ScanLists), std::string(17U << 20, ' '));
    CHECK(library.remove(Store::Systems, third).status == Status::CannotRead);
    put_text(store_file(Store::ScanLists), "[1," + list("c", "Third", entry(kThird)) + "]");
    CHECK(library.remove(Store::Systems, third).status == Status::InUse);
    CHECK(library.remove(Store::Systems, third, {u"c"}).status == Status::Ok);
    return 0;
}

/* A start goes on only with the records it was made from. */
int
start_holding() {
    make_library();
    put_stores(three_systems(), "", profile("p", "p25"));
    put_text(store_file(Store::Settings), R"({"decode/ppm":1})");
    const Peer peer;
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const std::vector<UsedRecord> used = {{Store::Systems, *library.find(Store::Systems, wide(kSystem))},
                                          {Store::Profiles, *library.find(Store::Profiles, u"p")},
                                          {Store::Settings, library.rows(Store::Settings).front()}};
    CHECK(library.start_holds(used).status == Status::Ok && library.start_holds({}).status == Status::Ok);
    /* What says nothing of the start, and other records. */
    CHECK(peer.save(Store::Systems, kSystem, R"({"lastHeard":7})") == Status::Ok);
    CHECK(peer.save(Store::Systems, kSecond, R"({"name":"other"})") == Status::Ok);
    CHECK(peer.save(Store::Settings, "", R"({"listen/lastStartedUid":"x","rr/username":"tester"})") == Status::Ok);
    CHECK(library.start_holds(used).status == Status::Ok);

    const auto refused = [&](Store store, const std::string& uid, const std::string& draft) {
        const std::string before = text_at(store_file(store));
        CHECK(peer.save(store, uid, draft) == Status::Ok);
        const Saved saved = library.start_holds(used);
        CHECK(saved.uid == wide(uid) && said(saved) == "It was changed meanwhile. Start it again.");
        put_text(store_file(store), before);
        CHECK(library.start_holds(used).status == Status::Ok);
        return saved.status;
    };
    CHECK(refused(Store::Systems, kSystem, R"({"freqMhz":"852.0"})") == Status::Clash);
    CHECK(refused(Store::Settings, "", R"({"decode/ppm":2})") == Status::Clash);
    CHECK(refused(Store::Profiles, "p", R"({"runtimeRef":"r9"})") == Status::Clash);
    peer.hold_lock();
    CHECK(Library(0).start_holds(used).status == Status::Busy);
    peer.let_go();
    CHECK(peer.remove(Store::Profiles, "p") == Status::Ok);
    const Saved gone = library.start_holds(used);
    CHECK(gone.status == Status::Deleted && said(gone) == "It was changed meanwhile. Start it again.");
    /* A store that is used is whole, also when what is left of it has the record. */
    CHECK(peer.add(Store::Profiles, "p", profile("p", "p25")) == Status::Ok);
    CHECK(library.start_holds(used).status == Status::Ok);
    const std::vector<UsedRecord> defaults = {{Store::Settings, record(kMark, "", "{}")}};
    for (const Store store : {Store::Systems, Store::Profiles, Store::Settings}) {
        const std::string before = text_at(store_file(store));
        put_text(store_file(store), store == Store::Settings ? "{" : "[1," + before.substr(1));
        CHECK(library.start_holds(store == Store::Settings ? defaults : used).status == Status::CannotRead);
        put_text(store_file(store), before);
    }
    put_text(at("library/mark"), kOtherMark);
    CHECK(said(library.start_holds(used)) == "Your lists were replaced. Nothing was changed. Choose again.");
    return 0;
}

/* What a pass that keeps the storage limit has to know, and that nobody saves while it removes a recording. */
int
protected_recordings() {
    make_library();
    put_stores(R"({"filePath":"/r/a.wav","sourceType":"file","uid":"0a0b0c0d-0000-4000-8000-000000000001"},)"
               R"({"filePath":"/r/no.wav","sourceType":"usb","uid":"0a0b0c0d-0000-4000-8000-000000000002"},)"
               R"({"extraArgs":"-v 1 -i /r/b.wav -i pulse","sourceType":"usb",)"
               R"("uid":"0a0b0c0d-0000-4000-8000-000000000003"})",
               "", "");
    share();
    Library library(kPatientMs);
    RecordingProtection told;
    const dsd_library::Pairing ours = dsd_library::pair_folder(in_temporary("data"), library_folder_config());
    constexpr dsd_library::OwnerUse kUse = dsd_library::OwnerUse::SystemsAndSettings;
    CHECK(
        !library.recording_protection(dsd_library::Pairing(), &told)); /* whose recordings they are, nobody can tell */
    CHECK(library.recording_protection(ours, &told) && told.limit == std::int64_t{1000} * 1000000);
    CHECK(told.played == std::vector<std::string>({"/r/a.wav", "/r/b.wav"}));
    /* As a start reads them: without the blank at the end, which is none of ASCII's, and a system's with the app's. */
    put_text(store_file(Store::Settings), "{\"decode/extraArgs\":\"-i /r/c.wav\xC2\xA0\"}");
    CHECK(library.recording_protection(ours, &told));
    CHECK(std::count(told.played.begin(), told.played.end(), "/r/c.wav") == 4);
    const std::string systems = text_at(store_file(Store::Systems));
    put_text(store_file(Store::Systems), R"([{"extraArgs":"-i","uid":"0a0b0c0d-0000-4000-8000-000000000001"}])");
    put_text(store_file(Store::Settings), R"({"decode/extraArgs":"/r/d.wav"})");
    CHECK(library.recording_protection(ours, &told) && told.played == std::vector<std::string>({"/r/d.wav"}));
    put_text(store_file(Store::Systems), systems);
    put_text(store_file(Store::Settings), R"({"decode/extraArgs":"-i /r/c.wav","recording/limitMb":250})");
    CHECK(library.recording_protection(ours, &told) && told.limit == std::int64_t{250} * 1000000);
    CHECK(std::count(told.played.begin(), told.played.end(), "/r/a.wav") == 1);
    CHECK(std::count(told.played.begin(), told.played.end(), "/r/c.wav") == 4); /* no system's, and each one's */
    put_text(store_file(Store::Settings), R"({"recording/limitMb":0})");
    CHECK(library.recording_protection(ours, &told) && told.limit == 0);

    dsd_library::OwnersLock lock;
    CHECK(library.owners_hold(ours, kUse, library.revision(), &lock));
    Library other(0);
    CHECK(other.load() == Status::Ok); /* reading goes on beside it */
    const Row row = *other.find(Store::Systems, wide(kSecond));
    CHECK(other.save(Store::Systems, row, fields(R"({"sourceType":"file"})")).status == Status::Busy);
    lock.release();
    CHECK(other.save(Store::Systems, row, fields(R"({"sourceType":"file"})")).status == Status::Ok);
    CHECK(!library.owners_hold(ours, kUse, library.revision(), &lock));
    /* It does not wait for a program that has the lock. */
    CHECK(library.recording_protection(ours, &told));
    dsd_file_lock* held = nullptr;
    CHECK(dsd_managed_lock(0, 0, &held) == DSD_MANAGED_OK);
    const int waits = library_folder_waits();
    CHECK(!library.owners_hold(ours, kUse, library.revision(), &lock) && library_folder_waits() == waits);
    dsd_file_lock_release(held);
    CHECK(library.recording_protection(ours, &told) && told.played.size() == 3
          && library.owners_hold(ours, kUse, library.revision(), &lock));
    lock.release();

    /* Nobody can tell. */
    for (const Store store : {Store::Settings, Store::Systems}) {
        const std::string before = text_at(store_file(store));
        for (const std::string& text : {std::string("no store"), std::string(17U << 20, ' ')}) {
            put_text(store_file(store), text);
            CHECK(!library.recording_protection(ours, &told));
        }
        put_text(store_file(store), before);
        CHECK(library.recording_protection(ours, &told));
    }
    return 0;
}

/* What a save makes of a record that another program changed too, once it is to go over that, and what it replaces. */
static void
check_over() {
    static const struct {
        const char* what;
        Store store;
        const char* opened;
        const char* draft;
        const char* theirs;
        const char* saved;
        std::vector<std::string> replaced;
    } kCases[] = {
        {"each its own field",
         Store::Systems,
         R"({"name":"A","hangtime":"2"})",
         R"({"name":"M"})",
         R"({"name":"T","hangtime":"4","later":true})",
         R"({"name":"M","hangtime":"4","later":true})",
         {"name (now T)"}},
        {"a field that is only handed over",
         Store::Systems,
         R"({"name":"A"})",
         R"({"name":"M","encKeyValue":""})",
         R"({"name":"T","decryptionProfileUid":"p"})",
         R"({"name":"M","decryptionProfileUid":"p"})",
         {"name (now T)"}},
        {"both the same",
         Store::Systems,
         R"({"name":"A","gainDb":10})",
         R"({"name":"M","gainDb":20})",
         R"({"name":"T","gainDb":20})",
         R"({"name":"M","gainDb":20})",
         {"name (now T)"}},
        {"power is for the receiver that had it",
         Store::Systems,
         R"({"sourceType":"usb","rtlSerial":"A","biasTee":0})",
         R"({"biasTee":1})",
         R"({"sourceType":"usb","rtlSerial":"B","biasTee":0})",
         R"({"sourceType":"usb","rtlSerial":"A","biasTee":1})",
         {"serial"}},
        {"a mode is for its receiver",
         Store::Systems,
         R"({"sourceType":"usb","decodeFlag":"-ft"})",
         R"({"decodeFlag":"-fA"})",
         R"({"sourceType":"udp","decodeFlag":"-ft"})",
         R"({"sourceType":"usb","decodeFlag":"-fA"})",
         {"receiver"}},
        {"another site of one system",
         Store::Systems,
         R"({"name":"A","rrSid":12,"rrSiteId":3})",
         R"({"name":"M","rrSid":12,"rrSiteId":4})",
         R"({"name":"T","rrSid":12,"rrSiteId":3})",
         R"({"name":"M","rrSid":12,"rrSiteId":4})",
         {"name (now T)"}},
        {"their site is none at this frequency",
         Store::Systems,
         R"({"freqMhz":"851"})",
         R"({"freqMhz":"852"})",
         R"({"freqMhz":"853","rrSid":12,"rrSiteId":3,"siteName":"North"})",
         R"({"freqMhz":"852"})",
         {"frequency (now 853)", "site"}},
        {"how it decrypts",
         Store::Systems,
         R"({"encKeyType":"basic","encKeyValue":"12","encForceKey":0})",
         R"({"encForceKey":1})",
         R"({"encKeyType":"hex","encKeyValue":"0A","encForceKey":0})",
         R"({"encKeyType":"basic","encKeyValue":"12","encForceKey":1})",
         {"keys"}},
        {"keys are for the system that had them",
         Store::Systems,
         R"({"rrSid":12,"freqMhz":"851"})",
         R"({"decryptionProfileUid":"mine"})",
         R"({"rrSid":13,"freqMhz":"852","decryptionProfileUid":"theirs"})",
         R"({"rrSid":12,"freqMhz":"851","decryptionProfileUid":"mine"})",
         {"frequency (now 852)", "decryption", "site"}},
        {"options can name another receiver",
         Store::Systems,
         R"({"sourceType":"airspy","airspy":{"serial":"A"}})",
         R"({"airspy":{"serial":"A","bias_tee":"true"}})",
         R"({"sourceType":"airspy","airspy":{"serial":"A"},"extraArgs":"--airspy-serial B"})",
         R"({"sourceType":"airspy","airspy":{"serial":"A","bias_tee":"true"}})",
         {"extra options"}},
        {"a bandwidth is for its mode",
         Store::Systems,
         R"({"decodeFlag":"-ft","bandwidthKhz":-1})",
         R"({"decodeFlag":"-fT"})",
         R"({"decodeFlag":"-ft","bandwidthKhz":48})",
         R"({"decodeFlag":"-fT","bandwidthKhz":-1})",
         {"bandwidth"}},
        {"a list that only goes badly with their site",
         Store::Systems,
         R"({"rrSiteId":3,"groupCsvPath":"/a.csv"})",
         R"({"groupCsvPath":"/b.csv"})",
         R"({"rrSiteId":4,"groupCsvPath":"/a.csv"})",
         R"({"rrSiteId":4,"groupCsvPath":"/b.csv"})",
         {}},
        {"entries, and a file there",
         Store::ScanLists,
         R"({"targetSource":"entries","entries":[]})",
         R"({"entries":[{"uid":"e","kind":"freq","freqMhz":"460"}]})",
         R"({"targetSource":"csv","entries":[],"targetsCsvPath":"/t.csv"})",
         R"({"targetSource":"entries","entries":[{"uid":"e","kind":"freq","freqMhz":"460"}]})",
         {"what it scans"}},
        {"a list's receiver and its times",
         Store::ScanLists,
         R"({"sourceType":"usb","rtlSerial":"A","defaultDwellMs":0,"defaultHoldMs":0})",
         R"({"biasTee":1,"defaultDwellMs":900})",
         R"({"sourceType":"usb","rtlSerial":"B","defaultDwellMs":800,"defaultHoldMs":700})",
         R"({"sourceType":"usb","rtlSerial":"A","biasTee":1,"defaultDwellMs":900,"defaultHoldMs":700})",
         {"serial", "default dwell"}},
    };

    for (const auto& one : kCases) {
        const Fields theirs = fields(one.theirs);
        const dsd_library::Merged over =
            dsd_library::put_over(one.store, fields(one.opened), fields(one.draft), theirs, theirs);
        const std::vector<Text> wrong = dsd_library::differing_fields(one.store, over.fields, fields(one.saved));
        if (!wrong.empty() || dsd_library::clash_words(one.store, over.replaced) != one.replaced) {
            std::fprintf(stderr, "over what another program changed: %s\n", one.what);
        }
        CHECK(wrong.empty() && over.clashes.empty());
        CHECK(dsd_library::clash_words(one.store, over.replaced) == one.replaced);
    }
    /* A field is by itself only when it is named here: all others go together, also one that nobody knows yet. */
    const auto stays = [](Store store, const Text& key, const char* draft) {
        const Fields theirs = {{key, {'7'}}};
        const Fields saved = dsd_library::put_over(store, Fields(), fields(draft), theirs, theirs).fields;
        return saved.count(key) != 0 && saved.at(key) == theirs.at(key);
    };
    const auto check_each = [&stays](Store store, std::vector<Text> keys, const std::vector<Text>& alone) {
        keys.emplace_back(u"later");
        for (const Text& key : keys) {
            const bool is_alone = std::find(alone.begin(), alone.end(), key) != alone.end();
            CHECK(stays(store, key, R"({"gainDb":20})") == is_alone);
            CHECK(stays(store, key, R"({"name":"M"})") == (key != u"name"));
        }
    };
    std::vector<Text> keys;
    for (const auto& row : dsd_library::system_table()) {
        keys.push_back(row.key);
    }
    check_each(Store::Systems, keys,
               {u"name", u"groupCsvPath", u"srcCsvPath", u"rememberTalkgroups", u"hangtime", u"lastHeard"});
    keys.clear();
    for (const auto& row : dsd_library::scan_list_table()) {
        keys.push_back(row.key);
    }
    check_each(Store::ScanLists, keys,
               {u"name", u"voiceOnly", u"skipSilent", u"defaultDwellMs", u"defaultHoldMs", u"lastHeard"});
    /* It has changed again since it was seen: when it was heard is no change. */
    const Fields seen = fields(R"({"name":"T"})");
    const auto again = [&seen](const char* now) {
        return dsd_library::put_over(Store::Systems, fields(R"({"name":"A"})"), fields(R"({"name":"M"})"), seen,
                                     fields(now));
    };
    CHECK(again(R"({"name":"T","lastHeard":7})").clashes.empty());
    CHECK(!again(R"({"name":"T","hangtime":"4"})").clashes.empty());
}

/* Every answer has a sentence. */
int
sentences() {
    make_library();
    put_stores("", "", profile("p", "p25") + "," + profile("p", "dmr") + "," + profile("q", "p25"));
    const Peer peer;
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const std::string before = text_at(store_file(Store::Profiles));
    Saved saved = library.remove(Store::Profiles, library.rows(Store::Profiles)[0]);
    CHECK(saved.status == Status::SameId && text_at(store_file(Store::Profiles)) == before);
    CHECK(said(saved) == "Two decryption profiles have the same id. Nothing was removed.");
    (void)peer.ask("use", Store::Systems, "//profile/q", "");
    saved = library.remove(Store::Profiles, *library.find(Store::Profiles, u"q"));
    CHECK(saved.status == Status::InUse && said(saved) == "Nothing was changed: it is in use by the desktop window.");
    (void)peer.ask("end-session", Store::Systems, "", "");

    CHECK(said(Saved()) == "It was not saved. The log says why.");

    /* What would be replaced: in the order of a form, each once, and a value only where it was typed and may be seen. */
    std::vector<dsd_library::Clash> replaced;
    for (const char16_t* const key :
         {u"encKeyValue", u"rrSid", u"decodeFlag", u"encKeyType", u"freqMhz", u"later", u"name"}) {
        replaced.push_back({key, true, u"value"});
    }
    CHECK(dsd_library::clash_words(Store::Systems, replaced)
          == std::vector<std::string>(
              {"name (now value)", "frequency (now value)", "mode", "keys", "site", "another setting"}));
    replaced = {{u"defaultHoldMs", false, {}},
                {u"name", false, {}},
                {u"entries", false, {}},
                {u"targetsCsvPath", false, {}},
                {u"skipSilent", true, u"1"}};
    CHECK(dsd_library::clash_words(Store::ScanLists, replaced)
          == std::vector<std::string>({"name", "skip silent channels", "default hold", "what it scans"}));
    check_over();

    std::vector<std::string> all;
    for (int status = static_cast<int>(Status::Ok) + 1; status <= static_cast<int>(Status::Failed); ++status) {
        saved = Saved();
        saved.status = static_cast<Status>(status);
        const std::string text = said(saved);
        CHECK(!text.empty() && text.find('%') == std::string::npos);
        all.push_back(text);
    }
    std::sort(all.begin(), all.end());
    CHECK(std::unique(all.begin(), all.end()) + 2 == all.end()); /* no library, and a mismatch without its message */
    saved.status = Status::ProfileMismatch;
    saved.message.id = MessageId::ProfileProtocol;
    CHECK(said(saved).find("The decryption profile is for another protocol.") == 0);
    saved = Saved();
    saved.status = Status::Clash;
    saved.clashes.emplace_back();
    CHECK(said(saved) == "Another program changed this too. Nothing was changed here.");
    saved.status = Status::Ok;
    CHECK(said(saved).empty());
    return 0;
}

} // namespace library_checks
