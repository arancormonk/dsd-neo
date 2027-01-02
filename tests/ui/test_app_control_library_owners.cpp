// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Whether the shared library knows all who own something (dsd-neo/app_control/library_owners.h): the part of
 * APP_CONTROL_LIBRARY_* (test_app_control_library.cpp) on what was lost of the lists.
 */

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_pairing.h"
#include "stored_record_checks.h"

namespace library_checks {

namespace {

using dsd_library::Damage;
using dsd_library::Owners;
using dsd_library::OwnerUse;
using dsd_library::Pairing;

Pairing
folder(Pairing::Is is) {
    Pairing out;
    out.is = is;
    return out;
}

constexpr OwnerUse kUse = OwnerUse::SystemsAndSettings;

} // namespace

/* Each answer, and that nobody saves while something is removed by it. */
int
owners_told() {
    make_library();
    put_stores(R"({"name":"one","uid":"0a0b0c0d-0000-4000-8000-000000000001"})", "", "");
    Library library(kPatientMs);
    const Pairing ours = dsd_library::pair_folder(in_temporary("data"), library_folder_config());
    CHECK(library.load() == Status::NotShared && library.reading() == Status::NotShared);
    CHECK(library.may_change() == Status::NotShared && library.owners(ours, kUse) == Owners::NotNow);
    share();
    CHECK(library.load() == Status::Ok && library.reading() == Status::Ok && library.may_change() == Status::Ok);
    CHECK(library.owners(ours, kUse) == Owners::Certain);
    CHECK(library.owners(folder(Pairing::Is::Several), kUse) == Owners::OtherFolder);
    CHECK(library.owners(folder(Pairing::Is::NotBrought), kUse) == Owners::OtherFolder);
    CHECK(library.owners(folder(Pairing::Is::Untold), kUse) == Owners::OtherFolder);

    dsd_library::OwnersLock lock;
    const std::uint64_t seen = library.revision();
    CHECK(!library.owners_hold(folder(Pairing::Is::Several), kUse, seen, &lock));
    CHECK(library.load() == Status::Ok && library.revision() == seen);
    CHECK(library.owners_hold(ours, kUse, seen, &lock));
    Library other(0);
    CHECK(other.load() == Status::Ok);
    const Row row = *other.find(Store::Systems, wide(kSystem));
    CHECK(other.save(Store::Systems, row, fields(R"({"name":"two"})")).status == Status::Busy);
    lock.release();
    CHECK(other.save(Store::Systems, row, fields(R"({"name":"two"})")).status == Status::Ok);
    CHECK(!library.owners_hold(ours, kUse, seen, &lock));
    {
        dsd_file_lock* mine = nullptr; /* nothing is held after a no */
        CHECK(dsd_managed_lock(0, 0, &mine) == DSD_MANAGED_OK);
        dsd_file_lock_release(mine);
    }
    /* Nor by rows that were read since: what goes was chosen by those before. */
    CHECK(library.load() == Status::Ok && library.revision() != seen);
    CHECK(!library.owners_hold(ours, kUse, seen, &lock));
    CHECK(library.owners_hold(ours, kUse, library.revision(), &lock));
    lock.release();

    /* What is shown stays when another program is busy, and nothing is decided by it. */
    dsd_file_lock* held = nullptr;
    CHECK(dsd_managed_lock(0, 0, &held) == DSD_MANAGED_OK);
    CHECK(other.load() == Status::Busy && other.reading() == Status::Busy && other.may_change() == Status::Ok);
    CHECK(other.rows(Store::Systems).size() == 1 && other.owners(ours, kUse) == Owners::NotNow);
    dsd_file_lock_release(held);
    CHECK(other.load() == Status::Ok && other.owners(ours, kUse) == Owners::Certain);

    const std::string before = text_at(store_file(Store::Systems));
    put_text(store_file(Store::Systems), "[7]");
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Lost);
    const Damage lost = library.damage();
    CHECK(lost.all.size() == 1 && lost.all[0].store == Store::Systems && lost.all[0].why == Damage::Why::Damaged);
    CHECK(lost == library.damage() && !(lost == Damage()) && !lost.has_settings());
    put_text(store_file(Store::Systems), "[8]");
    CHECK(library.load() == Status::Ok && !(lost == library.damage())); /* damaged once more */
    put_text(store_file(Store::Systems), std::string(std::size_t{17} << 20, ' '));
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::NotNow);
    put_text(store_file(Store::Systems), before);
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Certain);
    /* A profile names files, and owns no recording. */
    put_text(store_file(Store::Profiles), "[7]");
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Certain);
    CHECK(library.owners(ours, OwnerUse::FileReferences) == Owners::Lost);
    CHECK(dsd_library::owners_said(Owners::Certain, ours).id == dsd_session::MessageId::None);
    CHECK(dsd_library::owners_said(Owners::Lost, ours).id != dsd_session::MessageId::None);
    return 0;
}

namespace {

/* What was lost, as "systems gone, settings damaged (settings.json.unreadable-1)". */
std::string
lost_in(const Damage& damage) {
    static const char* const kStores[] = {"systems", "lists", "profiles", "settings"};
    static const char* const kWhy[] = {"damaged", "gone", "empty", "old", "before", "mended", "id", "unknown"};
    std::string out;
    for (const Damage::One& one : damage.all) {
        out += (out.empty() ? "" : ", ") + std::string(kStores[static_cast<int>(one.store)]) + " "
               + kWhy[static_cast<int>(one.why)] + (one.kept.empty() ? "" : " (" + one.kept + ")");
    }
    return out;
}

/* Whether the note is one of nothing. */
bool
says_nothing_lost() {
    const std::string text = text_at(loss_note_file());
    return text.find(R"({"id":")") == 0 && text.find(R"(","lost":[]})") != std::string::npos;
}

void
remove_store(Store store) {
    CHECK(dsd_remove_file(store_file(store).c_str()) == 0);
}

Owners
owners_now(Library* library, OwnerUse use = kUse) {
    CHECK(library->load() == Status::Ok);
    return library->owners(folder(Pairing::Is::Ours), use);
}

/* The user takes the folder @p data for the lists in @p config, once they were shown who is there. */
Pairing
take(const std::string& data, const std::string& config) {
    Pairing shown;
    shown.data_dir = data;
    (void)dsd_path_object(data.c_str(), &shown.object);
    shown = dsd_library::take_folder(shown, config);
    return shown.is == Pairing::Is::Ours ? shown : dsd_library::take_folder(shown, config);
}

/* While it lives the step @p step fails on files that have @p name in their path, but for the first @p good times. */
class Failing {
  public:
    Failing(FileStep step, const char* name, int good = 0) {
        g_step = step;
        g_good = good;
        g_name = name;
        dsd_library::step_hook_for_test([](FileStep now, const char* path) {
            const bool is_it = now == g_step && std::strstr(path, g_name) != nullptr && g_good-- <= 0;
            errno = EIO;
            return is_it ? StepFate::Fail : StepFate::Go;
        });
    }

    ~Failing() { dsd_library::step_hook_for_test(nullptr); }

    Failing(const Failing&) = delete;
    Failing& operator=(const Failing&) = delete;

  private:
    static FileStep g_step;
    static const char* g_name;
    static int g_good;
};

FileStep Failing::g_step = FileStep::Done;
const char* Failing::g_name = "";
int Failing::g_good = 0;

} // namespace

/* A store that is gone or damaged has lost something, and that outlives the save that makes it whole. */
int
losses_noted() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    CHECK(owners_now(&library) == Owners::Certain && lost_in(library.damage()).empty());
    remove_store(Store::Systems);
    CHECK(library.changed(false) && owners_now(&library) == Owners::Lost);
    CHECK(library.state(Store::Systems) == State::Missing && lost_in(library.damage()) == "systems gone");
    /* Without the note nothing is saved over it. */
    {
        const Failing note(FileStep::Write, "incomplete");
        CHECK(library.add(Store::Systems, record(kMark, kSystem, "{}")).status == Status::Failed);
    }
    CHECK(!is_there(store_file(Store::Systems)) && !is_there(loss_note_file()) && files_named(".tmp.") == 0);
    CHECK(peer.add(Store::Systems, kSystem, R"({"name":"one"})") == Status::Ok);
    CHECK(library.changed(false) && owners_now(&library) == Owners::Lost);
    CHECK(library.state(Store::Systems) == State::Whole && lost_in(library.damage()) == "systems gone");
    /* A second loss is another incident, and a save of it adds to the first. */
    const Damage first = library.damage();
    put_text(store_file(Store::Settings), "{");
    CHECK(owners_now(&library) == Owners::Lost && !(library.damage() == first));
    const Damage second = library.damage();
    CHECK(lost_in(second) == "systems gone, settings damaged" && second.has_settings() && !first.has_settings());
    put_text(store_file(Store::Settings), "{{");
    CHECK(library.load() == Status::Ok && !(library.damage() == second));
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"decode/autoPpm":true})")).status
          == Status::Ok);
    CHECK(lost_in(library.damage()) == "systems gone, settings damaged (settings.json.unreadable-1)");
    CHECK(owners_now(&library) == Owners::Lost);
    /* What is noted is seen also where nothing else changed. */
    Library other(kPatientMs);
    CHECK(other.load() == Status::Ok);
    CHECK(dsd_remove_file(loss_note_file().c_str()) == 0);
    CHECK(other.changed(false) && owners_now(&other) == Owners::Certain);
    return 0;
}

/* One more loss of the same kind is another one: who agreed to the first has not seen it. */
int
losses_again() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto lose = [&](const char* name) {
        remove_store(Store::Systems);
        CHECK(peer.add(Store::Systems, kSystem, std::string(R"({"name":")") + name + R"("})") == Status::Ok);
    };
    lose("one");
    CHECK(library.load() == Status::Ok);
    const Damage first = library.damage();
    lose("two");
    CHECK(library.load() == Status::Ok && lost_in(library.damage()) == lost_in(first));
    CHECK(!(library.damage() == first) && library.damage().all.back().which != first.all.back().which);
    CHECK(library.accept(first).status == Status::Clash && owners_now(&library) == Owners::Lost);
    /* A save that goes over nothing lost counts nothing. */
    const Damage second = library.damage();
    CHECK(peer.save(Store::Systems, kSystem, R"({"name":"three"})") == Status::Ok);
    CHECK(library.load() == Status::Ok && library.damage() == second);
    CHECK(library.accept(second).status == Status::Ok && owners_now(&library) == Owners::Certain);
    /* Nor is it one for the next that comes after it was agreed to. */
    lose("four");
    CHECK(library.load() == Status::Ok && lost_in(library.damage()) == lost_in(second));
    CHECK(library.accept(second).status == Status::Clash);
    /* Nor when the note went meanwhile, or cannot be understood, however often that is so. */
    for (const char* const note : {"", "", "{"}) {
        const Damage before = library.damage();
        put_text(loss_note_file(), note);
        CHECK(library.load() == Status::Ok && library.accept(before).status == Status::Clash);
        const Damage unknown = library.damage();
        CHECK(library.accept(unknown).status == Status::Ok);
        put_text(loss_note_file(), note);
        CHECK(library.load() == Status::Ok && lost_in(library.damage()) == "systems unknown");
        CHECK(library.damage().all[0].which != unknown.all[0].which);
        CHECK(library.accept(unknown).status == Status::Clash);
        CHECK(library.accept(library.damage()).status == Status::Ok);
        lose("five");
        CHECK(library.load() == Status::Ok && library.accept(before).status == Status::Clash);
    }
    const Damage noted = library.damage();
    CHECK(library.accept(noted).status == Status::Ok && files_named("incomplete.unreadable-") == 6);
    for (int n = 1; n <= 6; ++n) {
        CHECK(dsd_remove_file((loss_note_file() + ".unreadable-" + std::to_string(n)).c_str()) == 0);
    }
    CHECK(dsd_remove_file(loss_note_file().c_str()) == 0);
    lose("six");
    CHECK(library.load() == Status::Ok && lost_in(library.damage()) == lost_in(noted));
    CHECK(library.accept(noted).status == Status::Clash);
    return 0;
}

/* What was written into the note counts, also when it cannot be read again. */
int
losses_written() {
    make_library();
    share();
    Library library(kPatientMs);
    remove_store(Store::Systems);
    CHECK(library.load() == Status::Ok);
    {
        const Failing again(FileStep::Read, "incomplete");
        CHECK(library.accept(library.damage()).status == Status::Ok && library.damage().empty());
    }
    CHECK(says_nothing_lost());
    CHECK(owners_now(&library) == Owners::Certain);
    /* One that cannot be read now is another one when another file is there by then. */
    {
        const Failing unread(FileStep::Read, "incomplete");
        CHECK(owners_now(&library) == Owners::Lost && lost_in(library.damage()) == "systems unknown");
        const Damage shown = library.damage();
        CHECK(library.load() == Status::Ok && library.damage() == shown);
        put_text(loss_note_file(), R"({"id":"9","lost":[{"id":"9","store":"systems","why":"gone"}]})");
        CHECK(library.accept(shown).status == Status::Clash);
    }
    return 0;
}

/* Each loss is known by itself: the same one as long as nobody writes the note, and after that as long as it stands in
   it; and none is one that was there before, though the same is in the store. */
int
losses_known() {
    make_library();
    share();
    Library library(kPatientMs);
    const auto now = [&library]() {
        std::set<std::string> out;
        CHECK(library.load() == Status::Ok);
        for (const Damage::One& one : library.damage().all) {
            CHECK(!one.which.empty());
            CHECK(out.insert(std::to_string(static_cast<int>(one.store)) + one.which).second);
        }
        return out;
    };
    const auto save = [&library](Store store) { return library.add(store, record(kMark, "", "{}")).status; };
    std::set<std::string> seen;
    for (const char* const text : {"[7]", "[7]", "[8]"}) {
        remove_store(Store::Systems);
        put_text(store_file(Store::Profiles), text);
        const std::set<std::string> first = now();
        CHECK(first.size() == 2 && now() == first);
        CHECK(
            std::none_of(first.begin(), first.end(), [&seen](const std::string& one) { return seen.count(one) != 0; }));
        seen.insert(first.begin(), first.end());
        CHECK(save(Store::ScanLists) == Status::Ok && now() == first); /* over nothing that was lost */
        CHECK(save(Store::Profiles) == Status::Ok && save(Store::Systems) == Status::Ok);
        const std::set<std::string> noted = now();
        CHECK(noted.size() == 2 && save(Store::Systems) == Status::Ok && now() == noted);
        seen.insert(noted.begin(), noted.end());
        CHECK(library.accept(library.damage()).status == Status::Ok && now().empty());
    }
    return 0;
}

/* A note that cannot be read says that something was lost, and stays what it is until the user goes on without that. */
int
losses_unknown() {
    make_library();
    share();
    Library library(kPatientMs);
    const auto save_healthy = [&library]() { return library.add(Store::ScanLists, record(kMark, "", "{}")).status; };
    const char* const known = R"({"id":"1","lost":[{"id":"2","store":"systems","why":"gone"}]})";
    put_text(loss_note_file(), known);
    CHECK(owners_now(&library) == Owners::Lost && lost_in(library.damage()) == "systems gone");
    put_text(loss_note_file(), R"({"id":"1","lost":[]})");
    CHECK(owners_now(&library) == Owners::Certain);
    for (const char* const text :
         {"", "[]", "{}", R"({"id":"1"})", R"({"id":"1","lost":7})", R"({"lost":[]})", R"({"id":"","lost":[]})",
          R"({"id":1,"lost":[]})", R"({"id":"1","lost":[7]})", R"({"id":"1","lost":[]} )",
          R"({"id":"1","lost":[{"id":"2","store":"systems","why":"newer"}]})",
          R"({"id":"1","lost":[{"store":"systems","why":"gone"}]})"}) {
        put_text(loss_note_file(), text);
        CHECK(owners_now(&library) == Owners::Lost && lost_in(library.damage()) == "systems unknown");
        CHECK(save_healthy() == Status::Ok && text_at(loss_note_file()) == text);
    }
    /* Nothing is saved over another loss beside it, which could not be noted. */
    remove_store(Store::Systems);
    CHECK(library.load() == Status::Ok
          && library.add(Store::Systems, record(kMark, "", "{}")).status == Status::Failed);
    CHECK(!is_there(store_file(Store::Systems)));
    /* The settings can be what was lost. */
    CHECK(library.load() == Status::Ok && library.damage().has_settings());
    CHECK(library.accept(library.damage()).status == Status::Ok && owners_now(&library) == Owners::Certain);
    CHECK(text_at(store_file(Store::Settings)) == R"({"recording/limitMb":0})");
    CHECK(says_nothing_lost());
    /* It is not thrown away, for it can be somebody's, and nor is a folder. As long as it is there and no note is,
       something was lost. */
    const std::string aside = loss_note_file() + ".unreadable-1";
    CHECK(text_at(aside) == R"({"id":"1","lost":[{"store":"systems","why":"gone"}]})");
    CHECK(dsd_remove_file(loss_note_file().c_str()) == 0 && owners_now(&library) == Owners::Lost);
    CHECK(dsd_remove_file(aside.c_str()) == 0 && owners_now(&library) == Owners::Certain);
    CHECK(dsd_mkdir(loss_note_file().c_str(), 0700) == 0);
    CHECK(owners_now(&library) == Owners::Lost && save_healthy() == Status::Ok);
    CHECK(library.load() == Status::Ok);
    const Damage shown = library.damage();
    CHECK(library.accept(shown).status == Status::Ok && owners_now(&library) == Owners::Certain);
    CHECK(is_there(aside) && dsd_rmdir(aside.c_str()) == 0);
    /* A link in its place is another thing. */
    CHECK(dsd_remove_file(loss_note_file().c_str()) == 0);
    if (library_folder_link(at("nowhere").c_str(), loss_note_file().c_str()) != 0) {
        CHECK(library.load() == Status::Ok && lost_in(library.damage()) == "systems unknown");
        CHECK(library.damage().all[0].which != shown.all[0].which && library.accept(shown).status == Status::Clash);
        CHECK(library.accept(library.damage()).status == Status::Ok && owners_now(&library) == Owners::Certain);
        library_folder_empty(aside.c_str());
        CHECK(!is_there(aside));
    }
    return 0;
}

/* Going on with what is here beside a note that cannot be read, and stopped at any step: it is said again, or done, and
   once a store is replaced what was agreed to fits no later loss, though the same is lost again. */
int
losses_stopped() {
    make_library();
    share();
    const std::string aside = loss_note_file() + ".unreadable-1";
    put_text(store_file(Store::Settings), R"({"recording/limitMb":250})");
    for (const bool is_folder : {false, true}) {
        bool done = false;
        int replaced = 0;
        for (int number = 0; !done; ++number) {
            CHECK(number < 200);
            (void)dsd_remove_file(store_file(Store::Systems).c_str());
            (void)dsd_remove_file(loss_note_file().c_str());
            CHECK(is_folder ? dsd_mkdir(loss_note_file().c_str(), 0700) == 0 : true);
            if (!is_folder) {
                put_text(loss_note_file(), "{");
            }
            Library library(kPatientMs);
            CHECK(library.load() == Status::Ok && lost_in(library.damage()) == "systems unknown, systems gone");
            const Damage shown = library.damage();
            {
                /* A file is closed all the same: Windows removes none that is open. */
                const Steps stops([number](FileStep step, int at) {
                    return at < number               ? StepFate::Go
                           : step == FileStep::Close ? StepFate::DoneButFails
                                                     : StepFate::Fail;
                });
                done = library.accept(shown).status == Status::Ok;
            }
            Library next(kPatientMs);
            CHECK(next.load() == Status::Ok);
            CHECK(next.damage().empty() ? says_nothing_lost() : !done);
            if (is_there(store_file(Store::Systems))) {
                ++replaced;
                remove_store(Store::Systems);
                CHECK(next.load() == Status::Ok && next.accept(shown).status == Status::Clash);
            }
            CHECK(next.accept(next.damage()).status == Status::Ok && owners_now(&next) == Owners::Certain);
            CHECK(is_folder ? dsd_rmdir(aside.c_str()) == 0 : dsd_remove_file(aside.c_str()) == 0);
        }
        CHECK(replaced > 1);
    }
    return 0;
}

/* A library of a mark alone, and a save over damaged settings while the disk has no room for the one or the other. */
int
losses_without_room() {
    put_text(at(std::string("library") + kSeparator + "mark"), kMark);
    share();
    Library library(kPatientMs);
    CHECK(owners_now(&library) == Owners::Lost);
    CHECK(lost_in(library.damage()) == "systems gone, lists gone, profiles gone, settings gone");
    CHECK(library.accept(library.damage()).status == Status::Ok && owners_now(&library) == Owners::Certain);
    CHECK(files_named("") == 6 && text_at(store_file(Store::Settings)) == R"({"recording/limitMb":0})");

    const std::string damaged = R"({"recording/limitMb":250,)";
    const auto save = [&library]() {
        return library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"decode/autoPpm":true})"))
            .status;
    };
    put_text(store_file(Store::Settings), damaged);
    CHECK(library.load() == Status::Ok);
    /* However often it is tried, all is as it was, and no copy is left. */
    for (const char* const name : {"settings.json", "incomplete", "settings.json", "incomplete"}) {
        const Failing full(FileStep::Write, name);
        CHECK(save() == Status::Failed && text_at(store_file(Store::Settings)) == damaged);
        CHECK(files_named("") == 6 && owners_now(&library) == Owners::Lost);
    }
    /* Room for the note alone, which is true by then: the next try adds nothing to it. */
    for (int i = 0; i < 2; ++i) {
        const Failing full(FileStep::Aside, "settings.json");
        CHECK(save() == Status::Failed && text_at(store_file(Store::Settings)) == damaged);
        CHECK(files_named("") == 6 && lost_in(library.damage()) == "settings damaged");
    }
    CHECK(save() == Status::Ok && files_named("unreadable") == 1);
    CHECK(text_at(at(std::string("library") + kSeparator + "settings.json.unreadable-1")) == damaged);
    CHECK(lost_in(library.damage()) == "settings damaged (settings.json.unreadable-1)");
    /* The user removes the copy, and the next one has its name. */
    CHECK(dsd_remove_file(at(std::string("library") + kSeparator + "settings.json.unreadable-1").c_str()) == 0);
    put_text(store_file(Store::Settings), damaged);
    CHECK(library.load() == Status::Ok && save() == Status::Ok && library.load() == Status::Ok);
    CHECK(lost_in(library.damage()) == "settings damaged (settings.json.unreadable-1)");
    return 0;
}

/* An id that is replaced was somebody's, and that is so as well when the new one cannot be saved. */
int
losses_of_ids() {
    const std::string twice = std::string(R"([{"uid":")") + kSystem + R"("},{"uid":")" + kSystem + R"("}])";
    make_library();
    share();
    Library library(kPatientMs);
    put_text(store_file(Store::Systems), R"([{"name":"new"},{"name":"newer","uid":""},{"uid":null}])");
    CHECK(owners_now(&library) == Owners::Certain && !is_there(loss_note_file()));
    /* A number that is too large to be read was one. */
    put_text(store_file(Store::Systems), R"([{"uid":1e400}])");
    CHECK(owners_now(&library) == Owners::Lost && lost_in(library.damage()) == "systems id");
    CHECK(library.accept(library.damage()).status == Status::Ok);
    put_text(store_file(Store::Systems), twice);
    {
        const Failing store(FileStep::Write, "saved_systems");
        CHECK(owners_now(&library) == Owners::Lost && lost_in(library.damage()) == "systems id");
        CHECK(text_at(store_file(Store::Systems)) == twice);
        CHECK(owners_now(&library) == Owners::Lost); /* for as long as it runs */
    }
    /* Others with one id are another loss. */
    put_text(store_file(Store::Systems), twice.substr(0, twice.size() - 1) + R"(,{"name":"third"}])");
    CHECK(library.accept(library.damage()).status == Status::Clash);
    CHECK(library.changed(true) || library.load() == Status::Ok);
    CHECK(Library(kPatientMs).load() == Status::Ok && text_at(store_file(Store::Systems)) != twice);
    CHECK(owners_now(&library) == Owners::Lost && lost_in(library.damage()) == "systems id");
    return 0;
}

/* Failed between two of the stores, going on with what is here can be finished, and leaves no copy for nothing. */
int
losses_accepted_halfway() {
    make_library();
    share();
    Library library(kPatientMs);
    const std::string kept = at(std::string("library") + kSeparator + "saved_systems.json.unreadable-1");
    put_text(store_file(Store::Systems), "[7]");
    put_text(store_file(Store::ScanLists), "[8]");
    for (const FileStep step : {FileStep::Aside, FileStep::Replace, FileStep::Aside}) {
        CHECK(owners_now(&library) == Owners::Lost);
        const Failing fails(step, step == FileStep::Aside ? "scan_lists" : "saved_systems");
        CHECK(library.accept(library.damage()).status == Status::Failed);
        CHECK(files_named("unreadable") == 0 && lost_in(library.damage()) == "systems damaged, lists damaged");
    }
    /* Once one is in place the copies are needed. */
    {
        const Failing second(FileStep::Replace, "scan_lists");
        CHECK(owners_now(&library) == Owners::Lost && library.accept(library.damage()).status == Status::Failed);
    }
    CHECK(files_named("unreadable") == 2 && text_at(kept) == "[7]");
    CHECK(owners_now(&library) == Owners::Lost && library.accept(library.damage()).status == Status::Ok);
    /* The lists that a scan was started with are forgotten, whenever it was stopped. */
    put_text(store_file(Store::ScanLists), R"([{"uid":"a"},{"uid":"a"}])");
    put_text(store_file(Store::Settings), R"({"listen/lastStartedCompanions":["a"],"recording/limitMb":250})");
    put_text(loss_note_file(), "");
    {
        const Failing ids(FileStep::Write, "scan_lists");
        CHECK(library.load() == Status::Ok);
    }
    {
        const Failing second(FileStep::Replace, ".json", 1);
        CHECK(library.accept(library.damage()).status == Status::Failed);
    }
    CHECK(owners_now(&library) == Owners::Lost && library.accept(library.damage()).status == Status::Ok);
    CHECK(text_at(store_file(Store::Settings)) == R"({"recording/limitMb":250})");
    return 0;
}

/* Going on with what is here. */
int
losses_accepted() {
    const std::string lists = R"([{"uid":"a"},{"uid":"a"}])";
    make_library();
    share();
    Library library(kPatientMs);
    put_text(store_file(Store::Systems), R"([{"name":"one","uid":"0a0b0c0d-0000-4000-8000-000000000001"},7])");
    put_text(store_file(Store::ScanLists), lists);
    put_text(store_file(Store::Settings), R"({"listen/lastStartedCompanions":["a"]})");
    remove_store(Store::Profiles);
    CHECK(owners_now(&library) == Owners::Lost);
    const Damage shown = library.damage();
    CHECK(lost_in(shown) == "lists id, systems damaged, profiles gone");
    /* Not when something else was lost since, nor in another library, nor while something cannot be read. */
    put_text(store_file(Store::Systems), R"([{"name":"one","uid":"0a0b0c0d-0000-4000-8000-000000000001"},8])");
    CHECK(library.accept(shown).status == Status::Clash);
    const Damage now = library.damage();
    put_text(at(std::string("library") + kSeparator + "mark"), kOtherMark);
    CHECK(library.accept(now).status == Status::OtherLibrary);
    put_text(at(std::string("library") + kSeparator + "mark"), kMark);
    put_text(store_file(Store::Settings), std::string(std::size_t{17} << 20, ' '));
    CHECK(library.accept(now).status == Status::CannotRead && is_there(loss_note_file()));
    put_text(store_file(Store::Settings), R"({"listen/lastStartedCompanions":["a"],"tuner/ppm":3})");
    /* Stopped before the end it is still noted, and can be said again. */
    {
        const Failing note(FileStep::Write, "incomplete", 1); /* that of nothing, before a store is replaced */
        CHECK(library.accept(now).status == Status::Failed && files_named("unreadable") == 0);
        CHECK(owners_now(&library) == Owners::Lost && !is_there(store_file(Store::Profiles)));
    }
    {
        const Failing end(FileStep::Replace, "incomplete", 1);
        CHECK(library.accept(library.damage()).status == Status::Failed && is_there(store_file(Store::Profiles)));
    }
    CHECK(owners_now(&library) == Owners::Lost);
    CHECK(library.accept(library.damage()).status == Status::Ok);
    CHECK(owners_now(&library) == Owners::Certain);
    CHECK(owners_now(&library, OwnerUse::FileReferences) == Owners::Certain);
    CHECK(library.rows(Store::Systems).size() == 1 && text_at(store_file(Store::Profiles)) == "[]");
    CHECK(files_named("saved_systems.json.unreadable-1") == 1);
    /* A list with another id may be another one; the limit was not lost. */
    CHECK(text_at(store_file(Store::Settings)) == R"({"tuner/ppm":3})");
    CHECK(library.accept(Damage()).status == Status::OtherLibrary);
    return 0;
}

/* Without the settings nobody knows the limit of the recordings, and none goes until somebody sets one again. */
int
losses_of_settings() {
    make_library();
    share();
    Library library(kPatientMs);
    dsd_library::RecordingProtection told;
    const Pairing ours = folder(Pairing::Is::Ours);
    remove_store(Store::Settings);
    CHECK(owners_now(&library) == Owners::Lost && library.rows(Store::Settings).size() == 1);
    CHECK(!library.recording_protection(ours, &told));
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"decode/autoPpm":true})")).status
          == Status::Ok);
    CHECK(library.load() == Status::Ok && library.accept(library.damage()).status == Status::Ok);
    CHECK(text_at(store_file(Store::Settings)) == R"({"decode/autoPpm":true,"recording/limitMb":0})");
    CHECK(library.recording_protection(ours, &told) && told.limit == 0);
    /* One that was set since is the user's. */
    remove_store(Store::Settings);
    CHECK(library.load() == Status::Ok);
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"recording/limitMb":250})")).status
          == Status::Ok);
    CHECK(library.accept(library.damage()).status == Status::Ok);
    CHECK(library.recording_protection(ours, &told) && told.limit == std::int64_t{250} * 1024 * 1024);
    /* Whether one is there is a part of what was shown. */
    remove_store(Store::Settings);
    CHECK(library.load() == Status::Ok);
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"decode/autoPpm":true})")).status
          == Status::Ok);
    const Damage shown = library.damage();
    CHECK(shown.unsets_limit);
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"recording/limitMb":250})")).status
          == Status::Ok);
    CHECK(!library.damage().unsets_limit && library.accept(shown).status == Status::Clash);
    CHECK(library.accept(library.damage()).status == Status::Ok);
    /* One that no start takes is none. */
    for (const char* const limit : {"null", "-1", "\"much\"", "7"}) {
        remove_store(Store::Settings);
        CHECK(library.load() == Status::Ok);
        CHECK(library
                  .save(Store::Settings, library.rows(Store::Settings)[0],
                        fields(std::string(R"({"decode/autoPpm":true,"recording/limitMb":)") + limit + "}"))
                  .status
              == Status::Ok);
        CHECK(library.accept(library.damage()).status == Status::Ok);
        CHECK(library.recording_protection(ours, &told) && told.limit == 0);
    }
    return 0;
}

/* Whose the data folder is, which every run on a library notes there. */
int
folder_shared_with() {
    const std::string data = in_temporary("data");
    const std::string config = library_folder_config();
    const std::string other = in_temporary("other");
    const std::string note = data + "/shared-with";
    const auto pair = [&](const std::string& dir) {
        return dsd_library::pair_folder(data, dir, dsd_library::WasLoaded::Yes);
    };
    const auto pair_anew = [&](const std::string& dir) { /* as the next run does */
                                                         dsd_library::pair_forget_for_test();
                                                         return pair(dir);
    };
    make_library();
    CHECK(dsd_library::pair_folder("", config).is == Pairing::Is::Untold && pair("").is == Pairing::Is::Untold);
    CHECK(pair(config + "/nowhere").is == Pairing::Is::Untold && !is_there(data));
    CHECK(pair(config).is == Pairing::Is::Ours && pair(config + "/").is == Pairing::Is::Ours);
    CHECK(pair(config).data_dir == data);
    const std::string alone = text_at(note);
    CHECK(alone.find("\"folders\"") != std::string::npos);
    /* Another library finds this one there, and from then on neither is alone, whoever comes. */
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0 && dsd_mkdir((other + "/library").c_str(), 0700) == 0);
    const Pairing second = pair(other);
    CHECK(second.is == Pairing::Is::Several && second.others.size() == 1);
    const Pairing first = pair(config);
    CHECK(first.is == Pairing::Is::Several && first.others.size() == 1 && first.others != second.others);
    /* Also when that one was removed, or its drive is away. */
    CHECK(dsd_rmdir((other + "/library").c_str()) == 0);
    put_text(other + "/library.made", "");
    CHECK(pair_anew(config).is == Pairing::Is::Several);
    CHECK(dsd_remove_file((other + "/library.made").c_str()) == 0 && dsd_rmdir(other.c_str()) == 0);
    CHECK(pair_anew(config).is == Pairing::Is::Several);
    /* Only the user takes one out, also where there never was a library: its drive can be away, and the folder that it
       is mounted in is there. */
    CHECK(take(data, config).is == Pairing::Is::Ours && text_at(note) == alone);
    CHECK(pair(config).is == Pairing::Is::Ours);
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0 && pair_anew(other).is == Pairing::Is::Several);
    CHECK(pair_anew(config).is == Pairing::Is::Several && text_at(note) != alone);
    CHECK(take(data, config).is == Pairing::Is::Ours && pair(config).is == Pairing::Is::Ours);
    /* Nor is anything told that could not be noted, or without the lock. */
    CHECK(dsd_remove_file(note.c_str()) == 0);
    {
        const Failing write(FileStep::Write, "shared-with");
        CHECK(pair_anew(config).is == Pairing::Is::Untold && !is_there(note));
    }
    library_folder_break_locks(1);
    CHECK(pair_anew(config).is == Pairing::Is::Untold && !is_there(note));
    library_folder_break_locks(0);
    /* Old lists that are there beside a library were not brought, and it stays so. */
    for (const char* const name : {"/scan_lists.json", "/saved_systems.json.unreadable-3"}) {
        put_text(data + name, "[]");
        CHECK(pair_anew(config).is == Pairing::Is::NotBrought);
        CHECK(dsd_remove_file((data + name).c_str()) == 0);
        CHECK(pair_anew(config).is == Pairing::Is::NotBrought && pair(other).is == Pairing::Is::NotBrought);
        CHECK(take(data, config).is == Pairing::Is::Ours);
        CHECK(dsd_remove_file(note.c_str()) == 0);
    }
    /* They are those of whoever is in the note. */
    CHECK(pair_anew(other).is == Pairing::Is::Ours);
    put_text(data + "/scan_lists.json", "[]");
    CHECK(pair_anew(other).is == Pairing::Is::Ours && pair_anew(config).is == Pairing::Is::Several);
    CHECK(dsd_remove_file((data + "/scan_lists.json").c_str()) == 0 && dsd_rmdir(other.c_str()) == 0);
    return 0;
}

/* A program notes its library once, and is from then on never told more than it was the first time. */
int
folder_once_a_run() {
    const std::string data = in_temporary("data");
    const std::string config = library_folder_config();
    const std::string other = in_temporary("other");
    const std::string note = data + "/shared-with";
    const auto pair = [&](const std::string& dir) { return dsd_library::pair_folder(data, dir); };
    make_library();
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0 && dsd_mkdir((other + "/library").c_str(), 0700) == 0);
    CHECK(pair(config).is == Pairing::Is::Ours);
    const std::string ours = text_at(note);
    /* The user gives the folder to the other lists, in another program: this one does not come back into it. */
    CHECK(take(data, other).is == Pairing::Is::Ours);
    const std::string theirs = text_at(note);
    CHECK(pair(config).is == Pairing::Is::Several && pair(config).others.size() == 1 && text_at(note) == theirs);
    CHECK(dsd_library::pair_folder(data + "/", config + "/").is == Pairing::Is::Several && text_at(note) == theirs);
    CHECK(dsd_rmdir((other + "/library").c_str()) == 0); /* as if it never had one */
    CHECK(pair(config).is == Pairing::Is::Several && pair(config).others.size() == 1);
    put_text(note, ours);
    CHECK(pair(config).is == Pairing::Is::Ours);
    CHECK(dsd_remove_file(note.c_str()) == 0);
    CHECK(pair(config).is == Pairing::Is::Untold && !is_there(note));
    /* What could not be told at first is not told in this run, but to the user. */
    for (const char* const text : {"[]", ""}) {
        put_text(note, text);
        dsd_library::pair_forget_for_test();
        CHECK(pair(config).is == Pairing::Is::Untold);
        put_text(note, ours);
        CHECK(pair(config).is == Pairing::Is::Untold);
    }
    CHECK(take(data, config).is == Pairing::Is::Ours && pair(config).is == Pairing::Is::Ours);
    /* What could not be noted is noted for the others as soon as it can be, and says no more here. */
    CHECK(take(data, other).is == Pairing::Is::Ours);
    dsd_library::pair_forget_for_test();
    library_folder_break_locks(1);
    CHECK(pair(config).is == Pairing::Is::Untold && text_at(note) == theirs);
    library_folder_break_locks(0);
    CHECK(pair(config).is == Pairing::Is::Untold && text_at(note) != theirs);
    const std::string both = text_at(note);
    CHECK(dsd_library::pair_folder(data, other).is == Pairing::Is::Several && text_at(note) == both);
    /* Once: when the user takes it out after that, it does not come back. */
    put_text(note, theirs);
    CHECK(pair(config).is == Pairing::Is::Untold && text_at(note) == theirs);
    /* Another folder at the same path is another one. */
    CHECK(take(data, config).is == Pairing::Is::Ours);
    CHECK(dsd_move_to_free(data.c_str(), (data + "-away").c_str(), DSD_PATH_TYPE_DIR) == 0);
    CHECK(dsd_mkdir(data.c_str(), 0700) == 0);
    put_text(note, theirs);
    CHECK(pair(config).is == Pairing::Is::Several && text_at(note) != theirs);
    /* One that has another name by now is that, and is taken there. */
    const std::string renamed = in_temporary("third");
    CHECK(dsd_move_to_free(data.c_str(), renamed.c_str(), DSD_PATH_TYPE_DIR) == 0);
    const Pairing shown = dsd_library::pair_folder(renamed, config);
    CHECK(shown.is == Pairing::Is::Several && shown.data_dir == renamed);
    CHECK(dsd_library::take_folder(shown, config).is == Pairing::Is::Ours && !is_there(data));
    CHECK(text_at(renamed + "/shared-with") == ours);
    return 0;
}

/* What changes while the folder is registered or taken: nobody is put out whom the user was not shown, and another
   folder at the path is registered by itself. */
int
folder_changed_meanwhile() {
    const std::string data = in_temporary("data");
    const std::string config = library_folder_config();
    const std::string other = in_temporary("other");
    const std::string third = in_temporary("third");
    const std::string note = data + "/shared-with";
    const auto pair = [&](const std::string& dir) { return dsd_library::pair_folder(data, dir); };
    make_library();
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0);
    CHECK(pair(other).is == Pairing::Is::Ours);
    const Pairing shown = pair(config);
    CHECK(shown.is == Pairing::Is::Several && shown.others.size() == 1);
    /* A config folder that is not there yet: what was not told then is not told in this run, but noted. */
    CHECK(pair(third).is == Pairing::Is::Untold);
    CHECK(dsd_mkdir(third.c_str(), 0700) == 0);
    CHECK(pair(third).is == Pairing::Is::Untold && text_at(note).find("third") != std::string::npos);
    /* This run was told of the other one alone. */
    const std::string all = text_at(note);
    CHECK(pair(config).others.size() == 1);
    const Pairing now = dsd_library::take_folder(shown, config);
    CHECK(now.is == Pairing::Is::Several && now.others.size() == 2 && text_at(note) == all);
    CHECK(pair(config).is == Pairing::Is::Several);
    {
        const Failing write(FileStep::Write, "shared-with");
        CHECK(dsd_library::take_folder(now, config).others == now.others && text_at(note) == all);
    }
    CHECK(dsd_library::take_folder(now, config).is == Pairing::Is::Ours && pair(config).is == Pairing::Is::Ours);
    /* Another drive comes to the path before the user has agreed, with old lists of its own as well. */
    dsd_library::pair_forget_for_test();
    const std::string away = data + "-away";
    const std::string left = R"({"notBrought":true})";
    put_text(note, left);
    const Pairing left_out = pair(config);
    CHECK(left_out.is == Pairing::Is::NotBrought);
    CHECK(dsd_move_to_free(data.c_str(), away.c_str(), DSD_PATH_TYPE_DIR) == 0 && dsd_mkdir(data.c_str(), 0700) == 0);
    put_text(note, left);
    const Pairing another = dsd_library::take_folder(left_out, config);
    CHECK(another.is == Pairing::Is::NotBrought && text_at(note) == left);
    CHECK(dsd_library::take_folder(another, config).is == Pairing::Is::Ours && text_at(away + "/shared-with") == left);
    CHECK(dsd_remove_tree(away.c_str()) == 0);
#ifndef _WIN32 /* there the folder of an open file cannot be moved */
    static std::string moved;
    moved = data;
    put_text(note, all);
    dsd_library::pair_forget_for_test();
    dsd_library::step_hook_for_test([](FileStep step, const char* path) {
        if (step == FileStep::SyncFolder && std::strstr(path, "shared-with") != nullptr && !moved.empty()) {
            const std::string from = moved;
            moved.clear();
            CHECK(dsd_move_to_free(from.c_str(), (from + "-away").c_str(), DSD_PATH_TYPE_DIR) == 0);
            CHECK(dsd_mkdir(from.c_str(), 0700) == 0);
        }
        return StepFate::Go;
    });
    put_text(note, R"({"folders":["/somewhere/else"]})");
    CHECK(pair(config).is == Pairing::Is::Untold && !is_there(note));
    dsd_library::step_hook_for_test(nullptr);
    CHECK(pair(config).is == Pairing::Is::Untold && is_there(note));
#endif
    return 0;
}

/* Only what is written here is read, and one folder is one, whatever its name. */
int
folder_names() {
    const std::string data = in_temporary("data");
    const std::string config = library_folder_config();
    const std::string note = data + "/shared-with";
    const auto pair_anew = [&](const std::string& dir) {
        dsd_library::pair_forget_for_test();
        return dsd_library::pair_folder(data, dir);
    };
    make_library();
    CHECK(pair_anew(config).is == Pairing::Is::Ours);
    const std::string alone = text_at(note);
    const auto with_end = [&alone](const char* end) { return alone.substr(0, alone.size() - 3) + end; };
    CHECK(with_end("\"]}") == alone);
    put_text(note, with_end("/.\"]}"));
    CHECK(pair_anew(config).is == Pairing::Is::Ours && text_at(note) == with_end("/.\"]}"));
    /* What cannot be told is not written over, but by the user. */
    for (const std::string& text :
         {std::string(), std::string("[]"), std::string("{}"), std::string(R"({"folders":[]})"),
          std::string(R"({"folders":["here"]})"), std::string(R"({"folders":[""]})"), std::string(R"({"folders":[7]})"),
          std::string(R"({"notBrought":false})"), with_end("\",\"here\"]}"), with_end("\"],\"notBrought\":true}"),
          with_end("\"],\"since\":1}"), alone + "\n"}) {
        put_text(note, text);
        CHECK(pair_anew(config).is == Pairing::Is::Untold && text_at(note) == text);
    }
    CHECK(take(data, config).is == Pairing::Is::Ours && text_at(note) == alone);
#if !defined(_WIN32) && !defined(__APPLE__)
    /* A name that is no text would be another one when it is read again. */
    const std::string odd = in_temporary("odd-\xff");
    CHECK(dsd_mkdir(odd.c_str(), 0700) == 0);
    CHECK(pair_anew(odd).is == Pairing::Is::Untold && text_at(note) == alone);
    CHECK(take(data, odd).is == Pairing::Is::Several && text_at(note) == alone);
    CHECK(dsd_rmdir(odd.c_str()) == 0);
#endif
    return 0;
}

/* Whose the folder is can be looked at before there is a library, and nothing comes of that. */
int
folder_looked_at() {
    using dsd_library::FolderBefore;
    const std::string data = in_temporary("data");
    const std::string config = library_folder_config();
    const std::string note = data + "/shared-with";
    const auto look = [&]() { return dsd_library::folder_before(data, config); };
    CHECK(look() == FolderBefore::Free && !is_there(data));
    CHECK(dsd_mkdir(data.c_str(), 0700) == 0);
    put_text(data + "/saved_systems.json", "[]");
    CHECK(look() == FolderBefore::Free && !is_there(note) && !is_there(note + ".lock"));
    for (const char* const text : {R"({"folders":["/else/dsd-neo"]})", R"({"notBrought":true})", "{", ""}) {
        put_text(note, text);
        CHECK(look()
              == (std::strstr(text, "else") != nullptr         ? FolderBefore::Others
                  : std::strstr(text, "notBrought") != nullptr ? FolderBefore::NotBrought
                                                               : FolderBefore::Untold));
        CHECK(text_at(note) == text);
    }
    CHECK(dsd_remove_file(note.c_str()) == 0 && dsd_remove_file((data + "/saved_systems.json").c_str()) == 0);
    CHECK(dsd_library::pair_folder(data, config).is == Pairing::Is::Ours && look() == FolderBefore::Free);
    /* A config folder that cannot be told now is not another one. */
    CHECK(dsd_library::folder_before(data, config + "/nowhere") == FolderBefore::Untold);
#if !defined(_WIN32) && !defined(__APPLE__)
    /* One whose name is no text cannot be noted, whatever the note says. */
    const std::string odd = in_temporary("odd-\xff");
    CHECK(dsd_mkdir(odd.c_str(), 0700) == 0);
    const std::string mark = kMark;
    for (const char* const text : {R"({"notBrought":true})", R"({"folders":["/else/dsd-neo"]})"}) {
        put_text(note, text);
        const dsd_library::FolderMaker maker(data, odd, 0);
        CHECK(maker.note(dsd_library::Json(mark.begin(), mark.end())).reason == DSD_APP_LISTS_NO_RIGHT);
        CHECK(text_at(note) == text);
    }
    CHECK(dsd_rmdir(odd.c_str()) == 0);
#endif
    return 0;
}

/* Another program comes to the data folder with its lists after it was asked whose that is. */
int
folder_held() {
    const std::string data = in_temporary("data");
    const std::string other = in_temporary("other");
    make_library();
    share();
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0 && dsd_mkdir((other + "/library").c_str(), 0700) == 0);
    Library library(kPatientMs);
    const Pairing ours = dsd_library::pair_folder(data, library_folder_config());
    CHECK(library.load() == Status::Ok && library.owners(ours, kUse) == Owners::Certain);
    dsd_library::OwnersLock lock;
    CHECK(library.owners_hold(ours, kUse, library.revision(), &lock));
    /* It has to wait for the removal. */
    CHECK(dsd_library::pair_folder(data, other).is == Pairing::Is::Untold);
    lock.release();
    dsd_library::pair_forget_for_test();
    CHECK(dsd_library::pair_folder(data, other).is == Pairing::Is::Several);
    CHECK(library.owners(ours, kUse) == Owners::Certain); /* as it was asked */
    CHECK(!library.owners_hold(ours, kUse, library.revision(), &lock));
    /* Nothing is held after that. */
    dsd_file_lock* held = nullptr;
    CHECK(dsd_managed_lock(0, 0, &held) == DSD_MANAGED_OK);
    dsd_file_lock_release(held);
    CHECK(take(data, library_folder_config()).is == Pairing::Is::Ours);
    CHECK(library.owners_hold(ours, kUse, library.revision(), &lock));
    return 0;
}

/* Without a lock another program can save at any moment. */
int
owners_no_lock() {
    library_folder_break_locks(1);
    make_library();
    share();
    Library library;
    dsd_library::OwnersLock lock;
    const Pairing ours = folder(Pairing::Is::Ours);
    CHECK(library.load() == Status::Ok && library.may_change() == Status::ReadOnly);
    CHECK(library.owners(ours, kUse) == Owners::NoLock && !library.owners_hold(ours, kUse, library.revision(), &lock));
    return 0;
}

} // namespace library_checks
