// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The shared library (dsd-neo/app_control/library.h) between two real programs. One case per run, named by the
 * first argument; "--second <part> <folder> <word>" is how a case starts this program again.
 *
 * The lock between the programs is taken through the test (tests/CMakeLists.txt), which can play a file system without
 * locks. A program that shares does so until it ends, so a case starts its second process first.
 */

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/import_change.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_file.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "library_checks.h"
#include "library_files.h"
#include "library_folder.h"
#include "second_process.h"
#include "stored_record_checks.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#include <time.h>
#endif

#ifdef _WIN32
#define SEP "\\"
#else
#define SEP "/"
#endif

namespace library_checks {

static const char*
marks() {
    return library_folder_marks();
}

std::string
at(const std::string& name) {
    return std::string(library_folder_config()) + SEP + name;
}

std::string
store_file(Store store) {
    static const char* const kNames[] = {"saved_systems", "scan_lists", "decryption_profiles", "settings"};
    return at(std::string("library" SEP) + kNames[static_cast<int>(store)] + ".json");
}

std::string
loss_note_file() {
    return at("library" SEP "incomplete");
}

void
put_text(const std::string& path, const std::string& text) {
    /* Another file each time: one of the same size, written over within a tick of the clock, would look like the old one. */
    const std::string staged = path + ".put";
    std::FILE* const fp = dsd_fopen_private(staged.c_str(), "wb");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
    CHECK(dsd_move_over(staged.c_str(), path.c_str()) == 0);
}

std::string
text_at(const std::string& path) {
    std::FILE* const fp = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    if (fp == nullptr) {
        return "(none)";
    }
    std::string out;
    for (int c = std::fgetc(fp); c != EOF; c = std::fgetc(fp)) {
        out.push_back(static_cast<char>(c));
    }
    CHECK(std::fclose(fp) == 0);
    return out;
}

bool
is_there(const std::string& path) {
    return dsd_path_exists_nofollow(path.c_str()) == 1;
}

int
files_named(const std::string& part) {
    struct Count {
        std::string part;
        int found;
    } count = {part, 0};

    const auto look = [](const char* name, void* user) {
        Count* const seen = static_cast<Count*>(user);
        seen->found += std::strstr(name, seen->part.c_str()) != nullptr ? 1 : 0;
        return 0;
    };
    CHECK(dsd_dir_list(at("library").c_str(), look, &count) == 0);
    return count.found;
}

void
make_library() {
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        put_text(store_file(store), store == Store::Settings ? "{}" : "[]");
    }
    put_text(at("library" SEP "mark"), kMark);
}

void
share() {
    CHECK(dsd_managed_share(library_folder_config(), "terminal program") != DSD_MANAGED_UNSHARED);
}

Text
wide(const std::string& ascii) {
    return Text(ascii.begin(), ascii.end());
}

std::string
narrow(const Text& ascii) {
    std::string out;
    for (const char16_t c : ascii) {
        out.push_back(c < 0x80 ? static_cast<char>(c) : '?');
    }
    return out;
}

std::vector<std::string>
keys_of(const std::vector<dsd_library::Clash>& clashes) {
    std::vector<std::string> out;
    std::transform(clashes.begin(), clashes.end(), std::back_inserter(out),
                   [](const dsd_library::Clash& clash) { return narrow(clash.key); });
    return out;
}

static Fields
disk_fields(Store store, const std::string& uid) {
    const std::string text = text_at(store_file(store));
    const dsd_library::StoredRows read = dsd_library::split_rows(store, text.data(), text.size(), kMark);
    CHECK(read.state == State::Whole);
    for (const Row& row : read.rows) {
        if (narrow(row.uid) == uid) {
            return row.fields;
        }
    }
    return Fields();
}

std::string
on_disk(Store store, const std::string& uid) {
    const Fields found = disk_fields(store, uid);
    return found.empty() ? std::string() : object(found);
}

std::string
stored_value(Store store, const std::string& uid, const std::string& key) {
    const Fields found = disk_fields(store, uid);
    const auto field = found.find(wide(key));
    return field == found.end() ? std::string() : std::string(field->second.begin(), field->second.end());
}

Row
record(const std::string& mark, const std::string& uid, const std::string& text) {
    Row out;
    out.mark = mark;
    out.uid = wide(uid);
    out.fields = fields(text);
    return out;
}

/* ---- The other program ---- */

static int run(int argc, char** argv);

dsd_test_process*
start_part(const std::string& part, const std::string& word) {
    const char* const args[] = {"--second", part.c_str(), marks(), word.c_str(), nullptr};
    dsd_test_process* const process = dsd_test_process_start(run, args);
    CHECK(process != nullptr);
    return process;
}

int
run_part(const std::string& name, const std::string& word) {
    return dsd_test_process_wait(start_part(name, word));
}

std::string
in_temporary(const std::string& name) {
    return std::string(marks()) + SEP + name;
}

/* Its own start needs the lock for a moment. */
Peer::Peer() : m_process(start_part("peer", "")) {
    CHECK(dsd_test_mark_await(marks(), "peer-is-up") == 0);
    dsd_test_mark_clear(marks(), "peer-is-up");
}

Peer::~Peer() {
    (void)ask("end", Store::Systems, "", "");
    CHECK(dsd_test_process_wait(static_cast<dsd_test_process*>(m_process)) == 0);
    dsd_test_mark_clear(marks(), "answer");
}

Status
Peer::ask(const std::string& what, Store store, const std::string& uid, const std::string& draft) const {
    put_text(in_temporary("order"),
             what + "\n" + std::to_string(static_cast<int>(store)) + "\n" + uid + "\n" + draft + "\n");
    dsd_test_mark_clear(marks(), "done");
    CHECK(dsd_test_mark_set(marks(), "go") == 0);
    CHECK(dsd_test_mark_await(marks(), "done") == 0);
    dsd_test_mark_clear(marks(), "done");
    return static_cast<Status>(std::stoi(text_at(in_temporary("answer"))));
}

Status
Peer::save(Store store, const std::string& uid, const std::string& draft) const {
    return ask("save", store, uid, draft);
}

Status
Peer::add(Store store, const std::string& uid, const std::string& draft) const {
    return ask("add", store, uid, draft);
}

Status
Peer::remove(Store store, const std::string& uid) const {
    return ask("remove", store, uid, "{}");
}

void
Peer::hold_lock() const {
    (void)ask("hold", Store::Systems, "", "");
}

void
Peer::let_go() const {
    (void)ask("let-go", Store::Systems, "", "");
}

static Status
obey(Library* library, const std::vector<std::string>& order) {
    const Store store = static_cast<Store>(std::stoi(order[1]));
    CHECK(library->load() == Status::Ok);
    if (order[0] == "add") {
        return library->add(store, record(library->mark(), order[2], order[3])).status;
    }
    const Row* const opened = library->find(store, wide(order[2]));
    CHECK(opened != nullptr);
    return order[0] == "save" ? library->save(store, *opened, fields(order[3])).status
                              : library->remove(store, *opened).status;
}

static int
be_peer() {
    CHECK(dsd_managed_share(library_folder_config(), "desktop window") == DSD_MANAGED_SHARED);
    CHECK(dsd_test_mark_set(marks(), "peer-is-up") == 0);
    Library library(kPatientMs);
    dsd_file_lock* held = nullptr;
    std::vector<std::string> order;
    do {
        CHECK(dsd_test_mark_await(marks(), "go") == 0);
        dsd_test_mark_clear(marks(), "go");
        order.assign(1, "");
        for (const char c : text_at(in_temporary("order"))) {
            if (c == '\n') {
                order.emplace_back();
            } else {
                order.back().push_back(c);
            }
        }
        dsd_remove_file(in_temporary("order").c_str());
        Status answer = Status::Ok;
        if (order[0] == "hold") {
            CHECK(dsd_managed_lock(0, 0, &held) == DSD_MANAGED_OK);
        } else if (order[0] == "let-go") {
            dsd_file_lock_release(held);
        } else if (order[0] != "end" && !obey_reference(&library, order, &answer)
                   && !obey_removal(&library, order, &answer) && !obey_adding(&library, order, &answer)) {
            answer = obey(&library, order);
        }
        put_text(in_temporary("answer"), std::to_string(static_cast<int>(answer)));
        CHECK(dsd_test_mark_set(marks(), "done") == 0);
    } while (order[0] != "end");
    return 0;
}

/* ---- One step ---- */

static Steps::Before g_before;
static int g_steps;

static bool g_repeated;

static StepFate
before_step(FileStep step, const char* path) {
    static const char* const kLater[] = {"scan_lists.json", "decryption_profiles.json", "settings.json"};
    const int number = g_steps++;
    g_repeated = std::any_of(std::begin(kLater), std::end(kLater),
                             [path](const char* name) { return std::strstr(path, name) != nullptr; });
    return g_before ? g_before(step, number) : StepFate::Go;
}

Steps::Steps(Before before) {
    g_before = std::move(before);
    g_steps = 0;
    dsd_library::step_hook_for_test(before_step);
}

Steps::~Steps() {
    dsd_library::step_hook_for_test(nullptr);
    g_before = nullptr;
}

int
Steps::count() {
    return g_steps;
}

static int g_all_steps;
static bool g_locked;
static AllSteps::Before g_before_all;

static dsd_app_import_fate
before_import_step(dsd_app_import_step /*step*/, const char* /*from*/, const char* /*to*/) {
    g_repeated = false;
    const StepFate fate = g_before_all(g_all_steps++, true);
    errno = EIO;
    return fate == StepFate::Go     ? DSD_APP_IMPORT_STEP_GO
           : fate == StepFate::Fail ? DSD_APP_IMPORT_STEP_FAIL
                                    : DSD_APP_IMPORT_STEP_DONE_BUT_FAIL;
}

AllSteps::AllSteps(const Before& before)
    : m_steps([before](FileStep step, int /*number*/) {
          g_locked = g_locked || step == FileStep::Locked;
          const bool changes = step == FileStep::Replace || step == FileStep::Done || step == FileStep::Remove;
          const StepFate fate = before(g_all_steps++, changes);
          errno = EIO;
          return fate != StepFate::Go && step == FileStep::Close ? StepFate::DoneButFails : fate;
      }) {
    g_all_steps = 0;
    g_locked = false;
    g_before_all = before;
    dsd_app_import_change_steps_for_test(before_import_step);
}

AllSteps::~AllSteps() {
    dsd_app_import_change_steps_for_test(nullptr);
    g_before_all = nullptr;
}

int
AllSteps::count() {
    return g_all_steps;
}

bool
AllSteps::is_repeated() {
    return g_repeated;
}

bool
AllSteps::is_locked() {
    return g_locked;
}

Saved
change_while(const std::function<Saved()>& change, const std::function<void()>& meanwhile) {
    bool done = false;
    const Steps steps([&](FileStep step, int /*number*/) {
        if (step == FileStep::Lock && !done) {
            done = true;
            meanwhile();
        }
        return StepFate::Go;
    });
    const Saved saved = change();
    CHECK(done);
    return saved;
}

namespace {

const char* const kPlain = R"([{"decodeFlag":"-f1","freqMhz":"450.1","name":"one","uid":")"
                           "0a0b0c0d-0000-4000-8000-000000000001"
                           R"("}])";

/* ---- Who may use it ---- */

int
unshared() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    Library library;
    CHECK(library.changed(false));
    CHECK(library.load() == Status::NotShared);
    CHECK(library.mark().empty() && library.rows(Store::Systems).empty());
    CHECK(library.state(Store::Systems) == State::CannotRead);
    CHECK(library.add(Store::Systems, record(kMark, "", R"({"name":"two"})")).status == Status::NotShared);
    CHECK(library.save(Store::Systems, record(kMark, kSystem, "{}"), fields(R"({"name":"x"})")).status
          == Status::NotShared);
    CHECK(library.remove(Store::Systems, record(kMark, kSystem, "{}")).status == Status::NotShared);
    CHECK(text_at(store_file(Store::Systems)) == kPlain);
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_managed_lock(1, 0, &lock) == DSD_MANAGED_REFUSED && lock == nullptr);
    CHECK(files_named("") == 5 && !is_there(at("library.lock")));
    return 0;
}

void
check_reads_only() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    put_text(store_file(Store::ScanLists), R"([{"name":"no id"}])");
    share();
    Library library;
    CHECK(library.load() == Status::Ok);
    const Row* const row = library.find(Store::Systems, wide(kSystem));
    CHECK(row != nullptr);
    CHECK(library.save(Store::Systems, *row, fields(R"({"name":"x"})")).status == Status::ReadOnly);
    CHECK(library.remove(Store::Systems, *row).status == Status::ReadOnly);
    CHECK(library.add(Store::Settings, *row).status == Status::Failed);
    CHECK(library.add(Store::ScanLists, record(kMark, "", "{}")).status == Status::ReadOnly);
    CHECK(text_at(store_file(Store::Systems)) == kPlain);
    CHECK(!library.rows(Store::ScanLists).front().uid.empty());
    CHECK(text_at(store_file(Store::ScanLists)) == R"([{"name":"no id"}])");
    CHECK(files_named("") == 5);
    CHECK(!library.changed(true));
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_managed_lock(1, 0, &lock) == DSD_MANAGED_OK && lock == nullptr);
    CHECK(dsd_managed_lock(0, 0, &lock) == DSD_MANAGED_REFUSED && lock == nullptr);
}

/* Another program can save at any moment: no recording is removed. */
void
check_removes_nothing() {
    Library library;
    CHECK(library.load() == Status::Ok && !library.changed(false));
    dsd_library::Pairing ours;
    ours.is = dsd_library::Pairing::Is::Ours;
    dsd_library::RecordingProtection told;
    CHECK(!library.recording_protection(ours, &told));
}

int
no_locks() {
    library_folder_break_locks(1);
    check_reads_only();
    check_removes_nothing();
    return 0;
}

int
broken_locks() {
    library_folder_break_locks(2);
    check_reads_only();
    check_removes_nothing();
    return 0;
}

/* Where this user may not write it is read-only, and so are the imports. */
int
no_right() {
    library_folder_break_locks(3);
    check_reads_only();
    CHECK(dsd_managed_current_mode() == DSD_MANAGED_NO_LOCKS);
    const std::string import = at("imports" SEP "a.csv");
    const char* const path = import.c_str();
    dsd_file_lock* claim = nullptr;
    CHECK(dsd_managed_claim(&path, 1, &claim) == DSD_MANAGED_REFUSED && claim == nullptr);
    return 0;
}

/* ---- The folder goes ---- */

void
move_folder(const char* from, const char* to) {
    CHECK(dsd_move_to_free(at(from).c_str(), at(to).c_str(), DSD_PATH_TYPE_DIR) == 0);
}

/* The library goes right before a save or a load looks at its folder: nobody makes an empty one in its place. */
int
never_made() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row opened = *library.find(Store::Systems, wide(kSystem));
    const auto goes = []() { move_folder("library", "before"); };
    const auto is_whole = [](const std::string& text) {
        CHECK(!is_there(at("library")));
        move_folder("before", "library");
        CHECK(text_at(store_file(Store::Systems)) == text && files_named(".tmp.") == 0);
    };
    library_folder_before_check(goes);
    CHECK(library.save(Store::Systems, opened, fields(R"({"name":"x"})")).status == Status::Absent);
    is_whole(kPlain);
    CHECK(library.load() == Status::Ok);
    library_folder_before_check(goes);
    CHECK(library.load() == Status::Ok); /* it was read before */
    is_whole(kPlain);
    /* Between the check and the new file. */
    CHECK(library.load() == Status::Ok);
    {
        const Steps steps([&goes](FileStep step, int /*number*/) {
            if (step == FileStep::Stage) {
                goes();
            }
            return StepFate::Go;
        });
        CHECK(library.save(Store::Systems, opened, fields(R"({"name":"x"})")).status == Status::Absent);
    }
    is_whole(kPlain);
    CHECK(library.save(Store::Systems, opened, fields(R"({"name":"x"})")).status == Status::Ok);
    return 0;
}

/* The other program: puts "other" in the place of the library, and stops between the two renames until this one
   has looked for the folder and waits for the lock. */
int
swap() {
    CHECK(dsd_test_mark_await(marks(), "swap") == 0);
    CHECK(dsd_managed_share(library_folder_config(), "desktop window") == DSD_MANAGED_SHARED);
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_managed_lock(0, 0, &lock) == DSD_MANAGED_OK);
    move_folder("library", "before");
    CHECK(dsd_test_mark_set(marks(), "away") == 0);
    CHECK(dsd_test_mark_await(marks(), "waits") == 0);
    move_folder("other", "library");
    dsd_file_lock_release(lock);
    return 0;
}

/* The library, another one beside it, and a program that puts that in its place once it is told to. */
dsd_test_process*
start_swap() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    CHECK(dsd_mkdir(at("other").c_str(), 0700) == 0);
    put_text(at("other" SEP "mark"), kOtherMark);
    return start_part("swap", "");
}

/* Has it begin, and end once this program waits for the lock. */
void
swap_begins() {
    CHECK(dsd_test_mark_set(marks(), "swap") == 0);
    CHECK(dsd_test_mark_await(marks(), "away") == 0);
    library_folder_before_lock([]() { CHECK(dsd_test_mark_set(marks(), "waits") == 0); });
}

/* The change was made for the library before: it is refused, and both are as they were. */
void
check_swapped(const Library& library, const Saved& saved, dsd_test_process* other) {
    CHECK(saved.status == Status::OtherLibrary && dsd_test_process_wait(other) == 0);
    CHECK(library.mark() == kOtherMark && files_named("") == 1);
    CHECK(text_at(at("before" SEP "saved_systems.json")) == kPlain);
}

/* A save that is under way while another program puts another library in the place of this one. */
int
replaced_beside() {
    dsd_test_process* const other = start_swap();
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    library_folder_before_check(swap_begins);
    check_swapped(library,
                  library.save(Store::Systems, *library.find(Store::Systems, wide(kSystem)), fields(R"({"name":"x"})")),
                  other);
    return 0;
}

/* The same with a change that is the first thing a program does, so that it has just read the old one. */
int
replaced_at_first() {
    dsd_test_process* const other = start_swap();
    share();
    Library library(kPatientMs);
    library_folder_before_check([]() { library_folder_before_check(swap_begins); });
    check_swapped(library, library.add(Store::Systems, record(kMark, kSecond, "{}")), other);
    return 0;
}

/* And with the folder gone for the moment in which the new file was to be made: the other library is there before
   anybody can look again. */
int
replaced_while_staged() {
    make_library();
    CHECK(dsd_mkdir(at("other").c_str(), 0700) == 0);
    put_text(at("other" SEP "mark"), kOtherMark);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    dsd_neo_log_set_tap(
        [](dsd_neo_log_level_t, const char* text, void*) {
            if (std::strstr(text, "could be written") != nullptr) {
                move_folder("other", "library");
            }
        },
        nullptr);
    const Steps steps([](FileStep step, int /*number*/) {
        if (step == FileStep::Stage) {
            move_folder("library", "before");
        }
        return StepFate::Go;
    });
    CHECK(library.add(Store::Systems, record(kMark, kSecond, "{}")).status == Status::OtherLibrary);
    CHECK(library.mark() == kOtherMark && files_named("") == 1);
    return 0;
}

/* Nobody else can look into the library once it was loaded. */
int
private_folder() {
#if DSD_PLATFORM_WIN_NATIVE
    return library_folder_not_checked("modes: Windows has none (PLATFORM_PRIVATE_DIR_*)");
#else
    if (library_folder_keeps_modes() == 0) {
        return library_folder_not_checked("modes: this file system keeps none");
    }
    make_library();
    CHECK(::chmod(at("library").c_str(), 0755) == 0);
    share();
    Library library;
    CHECK(library.load() == Status::Ok);
    struct stat st = {};
    CHECK(::stat(at("library").c_str(), &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK(library.add(Store::Systems, record(kMark, kSystem, "{}")).status == Status::Ok);
    CHECK(::stat(store_file(Store::Systems).c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
    return 0;
#endif
}

std::string g_log;

void
keep_log(dsd_neo_log_level_t /*level*/, const char* text, void* /*ctx*/) {
    g_log += text;
}

/* A file system that keeps no rights: it goes on, and says so once. */
int
no_rights() {
    make_library();
    library_folder_private_answer(1);
    dsd_neo_log_set_tap(keep_log, nullptr);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    CHECK(library.add(Store::Systems, record(kMark, kSystem, "{}")).status == Status::Ok);
    CHECK(library.load() == Status::Ok && Library(kPatientMs).load() == Status::Ok);
    dsd_neo_log_set_tap([](dsd_neo_log_level_t, const char*, void*) {}, nullptr);
    const std::string said = "keeps no rights";
    const std::size_t first = g_log.find(said);
    CHECK(first != std::string::npos && g_log.find(said, first + 1) == std::string::npos);
    return 0;
}

/* A folder that others can enter, and that cannot be helped: nothing is written into it. */
int
not_private() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    share();
    library_folder_private_answer(-1);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    CHECK(library.save(Store::Systems, *library.find(Store::Systems, wide(kSystem)), fields(R"({"name":"x"})")).status
          == Status::ReadOnly);
    CHECK(text_at(store_file(Store::Systems)) == kPlain && files_named("") == 5);
    library_folder_private_answer(0);
    CHECK(library.load() == Status::Ok);
    CHECK(library.add(Store::Systems, record(kMark, kSecond, "{}")).status == Status::Ok);
    /* It is looked at again before each save. */
    library_folder_private_answer(-1);
    CHECK(library.remove(Store::Systems, *library.find(Store::Systems, wide(kSecond))).status == Status::ReadOnly);
    library_folder_private_answer(0);
    CHECK(library.remove(Store::Systems, *library.find(Store::Systems, wide(kSecond))).status == Status::Ok);
    /* One that is private and takes no new file. */
    const auto save = [&library]() {
        return library.save(Store::Systems, *library.find(Store::Systems, wide(kSystem)), fields(R"({"name":"x"})"))
            .status;
    };
    for (const int error : {EACCES, EPERM, EROFS, EIO}) {
        const Steps steps([error](FileStep step, int /*number*/) {
            errno = error;
            return step == FileStep::Stage ? StepFate::Fail : StepFate::Go;
        });
        CHECK(save() == (error == EIO ? Status::Failed : Status::ReadOnly));
    }
    const std::string dir = at("library");
    if (library_folder_read_only(dir.c_str(), 1) != 0) {
        const Status status = save();
        (void)library_folder_read_only(dir.c_str(), 0);
        CHECK(status == Status::ReadOnly);
    }
    CHECK(text_at(store_file(Store::Systems)) == kPlain && save() == Status::Ok);
    return 0;
}

/* ---- What is found ---- */

void
check_cannot_be_read(Library* library) {
    CHECK(library->load() == Status::CannotRead);
    CHECK(library->mark().empty() && library->rows(Store::Settings).empty());
    CHECK(library->state(Store::Settings) == State::CannotRead);
    CHECK(library->add(Store::Systems, record(kMark, "", "{}")).status == Status::CannotRead);
}

int
no_library() {
    const std::string dir = at("library");
    const std::string mark = at("library" SEP "mark");
    share();
    Library library;
    check_cannot_be_read(&library); /* the folder without a mark */
    for (const char* const text : {"", "0a0b", "0A0B0C0D0A0B0C0D0A0B0C0D0A0B0C0D", "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0dx",
                                   "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0g"}) {
        put_text(mark, text);
        check_cannot_be_read(&library);
    }
    CHECK(files_named("") == 1);
    make_library();
    CHECK(library.changed(false));
    CHECK(library.load() == Status::Ok && library.mark() == kMark);
    CHECK(dsd_remove_file(mark.c_str()) == 0);
    CHECK(library.changed(false));
    check_cannot_be_read(&library);

    library_folder_empty(at("library" SEP "decryption").c_str());
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        CHECK(dsd_remove_file(store_file(store).c_str()) == 0);
    }
    CHECK(dsd_rmdir(dir.c_str()) == 0);
    CHECK(library.load() == Status::Absent);
    CHECK(!library.changed(false));
    CHECK(library.add(Store::Systems, record(kMark, "", "{}")).status == Status::Absent);
    CHECK(!is_there(dir)); /* nobody makes it here */
    return 0;
}

int
states() {
    make_library();
    share();
    Library library;
    CHECK(library.load() == Status::Ok);
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        CHECK(library.state(store) == State::Whole && library.rows(store).empty());
        CHECK(library.find(store, Text()) == nullptr);
    }
    CHECK(library.state(Store::Settings) == State::Whole && library.rows(Store::Settings).size() == 1);
    CHECK(library.find(Store::Settings, Text())->fields.empty());
    CHECK(library.find(Store::Settings, Text())->mark == kMark);
    CHECK(files_named("") == 5);

    /* One store that cannot be read is no reason to do without the others. */
    CHECK(dsd_remove_file(store_file(Store::Systems).c_str()) == 0);
    CHECK(dsd_mkdir(store_file(Store::Systems).c_str(), 0700) == 0);
    put_text(store_file(Store::ScanLists), "[1,{\"uid\":\"a\"}]");
    put_text(store_file(Store::Profiles), "[{\"uid\":\"p\"}]");
    put_text(store_file(Store::Settings), "{\"decode/autoPpm\":");
    CHECK(library.changed(false));
    CHECK(library.load() == Status::Ok);
    CHECK(library.state(Store::Systems) == State::CannotRead && library.rows(Store::Systems).empty());
    CHECK(library.state(Store::ScanLists) == State::Damaged && library.rows(Store::ScanLists).size() == 1);
    CHECK(library.state(Store::Profiles) == State::Whole && library.rows(Store::Profiles).size() == 1);
    CHECK(library.state(Store::Settings) == State::Damaged && library.rows(Store::Settings).size() == 1);
    CHECK(!library.changed(false) && library.changed(true)); /* what cannot be read is looked at again */
    CHECK(library.add(Store::Systems, record(kMark, "", "{}")).status == Status::CannotRead);
    CHECK(library.save(Store::Systems, record(kMark, kSystem, "{}"), Fields()).status == Status::CannotRead);
    CHECK(library.remove(Store::Systems, record(kMark, kSystem, "{}")).status == Status::CannotRead);
    CHECK(library.add(Store::Profiles, record(kMark, "q", "{}")).status == Status::Ok);
    CHECK(dsd_rmdir(store_file(Store::Systems).c_str()) == 0);

    /* Over the limit. */
    put_text(store_file(Store::Systems), std::string(17U << 20, ' '));
    CHECK(library.load() == Status::Ok);
    CHECK(library.state(Store::Systems) == State::CannotRead);
    CHECK(library.add(Store::Systems, record(kMark, "", "{}")).status == Status::CannotRead);
    CHECK(files_named("unreadable") == 0);
    /* Once it can be read again a change finds that by itself. */
    put_text(store_file(Store::Systems), kPlain);
    CHECK(library.add(Store::Systems, record(kMark, kSecond, "{}")).status == Status::Ok);
    CHECK(library.rows(Store::Systems).size() == 2);
#if !DSD_PLATFORM_WIN_NATIVE
    /* A link is not followed. */
    CHECK(dsd_remove_file(store_file(Store::Profiles).c_str()) == 0);
    if (library_folder_link(store_file(Store::Systems).c_str(), store_file(Store::Profiles).c_str()) != 0) {
        CHECK(library.load() == Status::Ok);
        CHECK(library.state(Store::Profiles) == State::CannotRead);
        CHECK(dsd_remove_file(store_file(Store::Profiles).c_str()) == 0);
    }
#endif
    return 0;
}

int
damaged() {
    make_library();
    const std::string broken = R"([{"name":"one","uid":"a"},7,{"name":"none"}])";
    put_text(store_file(Store::ScanLists), broken);
    put_text(store_file(Store::ScanLists) + ".unreadable-1", "earlier");
    put_text(store_file(Store::Settings), "{");
    share();
    Library library;
    CHECK(library.load() == Status::Ok);
    CHECK(text_at(store_file(Store::ScanLists)) == broken); /* looking at it changes nothing */
    /* The record without an id has one until it is saved with the others. */
    const Row nameless = library.rows(Store::ScanLists)[1];
    CHECK(!nameless.uid.empty());
    CHECK(library.load() == Status::Ok && library.rows(Store::ScanLists)[1].uid == nameless.uid);
    /* One that is not among those that could be read may be in the rest. */
    CHECK(library.save(Store::ScanLists, record(kMark, "gone", "{}"), fields(R"({"name":"x"})")).status
          == Status::CannotRead);
    CHECK(library.remove(Store::ScanLists, record(kMark, "gone", "{}")).status == Status::CannotRead);
    const Saved saved = library.save(Store::ScanLists, nameless, fields(R"({"name":"two"})"));
    CHECK(saved.status == Status::Ok && saved.kept_as == "scan_lists.json.unreadable-2");
    CHECK(text_at(store_file(Store::ScanLists) + ".unreadable-1") == "earlier");
    CHECK(text_at(store_file(Store::ScanLists) + ".unreadable-2") == broken);
    CHECK(library.state(Store::ScanLists) == State::Whole && library.rows(Store::ScanLists).size() == 2);
    CHECK(stored_value(Store::ScanLists, "a", "name") == "\"one\"");
    CHECK(stored_value(Store::ScanLists, narrow(nameless.uid), "name") == "\"two\"");
    CHECK(library.save(Store::ScanLists, *library.find(Store::ScanLists, u"a"), fields(R"({"name":"x"})")).kept_as
          == "");
    CHECK(files_named("scan_lists.json.unreadable") == 2 && files_named(".tmp.") == 0);

    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"tuner/gainDb":20})")).kept_as
          == "settings.json.unreadable-1");
    CHECK(text_at(store_file(Store::Settings)) == R"({"tuner/gainDb":20})");
    CHECK(text_at(store_file(Store::Settings) + ".unreadable-1") == "{");

    /* No name is left for another one, so nothing changes. */
    put_text(store_file(Store::Settings), "[");
    for (int n = 2; n <= 99; ++n) {
        put_text(store_file(Store::Settings) + ".unreadable-" + std::to_string(n), "earlier");
    }
    CHECK(library.load() == Status::Ok);
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"tuner/gainDb":20})")).status
          == Status::Failed);
    CHECK(text_at(store_file(Store::Settings)) == "[" && files_named(".tmp.") == 0);
    return 0;
}

/* Every record gets an id, both programs see the same, and it is noted that some had another one. */
int
missing_ids() {
    make_library();
    const Peer peer;
    put_text(store_file(Store::Systems),
             std::string(R"([{"name":"one","uid":"{0A0B0C0D-0000-4000-8000-000000000001}"},{"name":"two"},{"uid":")")
                 + kSystem + R"("},{"uid":"no id"}])");
    put_text(store_file(Store::ScanLists),
             R"([{"uid":"a","entries":[{"uid":"e"},{"uid":"e"},{"name":"n"}]},{"uid":"a","entries":[{"uid":"e"}]},)"
             R"({"uid":7,"targetSource":"csv","entries":[{}]}])");
    put_text(store_file(Store::Profiles), R"([{"label":"one"},{"uid":"p"},{"uid":"p"},{"uid":"not/one"}])");
    put_text(store_file(Store::Settings), R"({"listen/lastStartedCompanions":["a"],"listen/lastStartedUid":"a"})");
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    CHECK(text_at(store_file(Store::Settings))
          == R"({"listen/lastStartedCompanions":["a"],"listen/lastStartedUid":"a"})");
    const std::string noted = text_at(loss_note_file());
    CHECK(noted.find(R"("store":"systems","why":"otherId"},{)") != std::string::npos);
    CHECK(noted.find(R"("store":"scanLists","why":"otherId"}]})") != std::string::npos);
    const std::vector<Row> systems = library.rows(Store::Systems);
    std::set<Text> ids;
    for (const Row& row : systems) {
        CHECK(row.uid.size() == 36 && ids.insert(row.uid).second);
        CHECK(!on_disk(Store::Systems, narrow(row.uid)).empty());
    }
    CHECK(narrow(systems[0].uid) == kSystem && systems.size() == 4);
    CHECK(stored_value(Store::Systems, kSystem, "uid") == R"("{0A0B0C0D-0000-4000-8000-000000000001}")");

    CHECK(library.rows(Store::ScanLists)[0].uid == u"a" && library.rows(Store::ScanLists)[2].uid == u"7");
    CHECK(library.rows(Store::ScanLists)[1].uid.size() == 36);
    std::set<Text> entries;
    std::size_t count = 0;
    for (const Row& row : library.rows(Store::ScanLists)) {
        const auto list = dsd_library::read_scan_list(row.fields);
        for (const auto& entry : list.entries) {
            CHECK(!entry.uid.empty());
            entries.insert(entry.uid);
            ++count;
        }
    }
    CHECK(count == 4 && entries.size() == 4);
    CHECK(dsd_library::read_scan_list(library.rows(Store::ScanLists)[0].fields).entries[0].uid == u"e");
    /* A list that runs from a file has entries nobody reads. */
    CHECK(stored_value(Store::ScanLists, "7", "entries") == "[{}]");
    /* A profile without an id can be named by nothing; it stays as it is. */
    CHECK(library.rows(Store::Profiles)[0].uid.empty() && library.rows(Store::Profiles)[3].uid.empty());
    CHECK(text_at(store_file(Store::Profiles)) == R"([{"label":"one"},{"uid":"p"},{"uid":"p"},{"uid":"not/one"}])");

    /* The other program finds the same id. */
    CHECK(peer.save(Store::Systems, narrow(systems[1].uid), R"({"name":"three"})") == Status::Ok);
    CHECK(library.changed(false));
    CHECK(library.load() == Status::Ok);
    CHECK(library.rows(Store::Systems)[1].uid == systems[1].uid);
    CHECK(library.remove(Store::Profiles, library.rows(Store::Profiles)[0]).status == Status::Failed);
    /* Of two that have one id nobody can tell which one is meant. */
    CHECK(library.remove(Store::Profiles, *library.find(Store::Profiles, u"p")).status == Status::SameId);
    CHECK(library.rows(Store::Profiles).size() == 4);

    /* The entries of a new list give way to those that are there. */
    const Saved added = library.add(Store::ScanLists, record(kMark, "b", R"({"entries":[{"uid":"e"},{"uid":"f"}]})"));
    CHECK(added.status == Status::Ok);
    const auto list = dsd_library::read_scan_list(library.find(Store::ScanLists, u"b")->fields);
    CHECK(list.entries[0].uid.size() == 36 && list.entries[1].uid == u"f");
    CHECK(library
              .save(Store::ScanLists, *library.find(Store::ScanLists, u"a"),
                    fields(R"({"entries":[{"uid":"f"},{"uid":"e"}]})"))
              .status
          == Status::Ok);
    const auto edited = dsd_library::read_scan_list(library.find(Store::ScanLists, u"a")->fields);
    CHECK(edited.entries[0].uid.size() == 36 && edited.entries[1].uid == u"e");
    return 0;
}

/* ---- One program ---- */

int
records() {
    make_library();
    share();
    Library library(kPatientMs);
    /* The first call loads. */
    const Saved first = library.add(Store::Systems, record(kMark, "", R"({"name":"one","zNew":[1.0,{"b":1,"a":2}]})"));
    CHECK(first.status == Status::Ok && first.uid.size() == 36 && first.clashes.empty() && first.kept_as.empty());
    const std::string uid = narrow(first.uid);
    CHECK(text_at(store_file(Store::Systems)) == R"([{"name":"one","uid":")" + uid + R"(","zNew":[1,{"a":2,"b":1}]}])");
    CHECK(library.find(Store::Systems, first.uid)->mark == kMark);
    CHECK(!library.changed(true));

    /* One with an id keeps it, once. */
    for (const Store store : {Store::ScanLists, Store::Profiles}) {
        CHECK(library.add(store, record(kMark, "new-1", R"({"name":"n","uid":"other"})")).uid == u"new-1");
        const Saved again = library.add(store, record(kMark, "new-1", R"({"name":"m"})"));
        CHECK(again.status == Status::Clash && keys_of(again.clashes) == std::vector<std::string>({"uid"}));
        CHECK(library.rows(store).size() == 1 && stored_value(store, "new-1", "name") == "\"n\"");
    }
    CHECK(library.add(Store::Systems, record(kMark, "new-1", "{}")).status == Status::Failed);
    CHECK(library.add(Store::Profiles, record(kMark, "not/one", "{}")).status == Status::Failed);
    CHECK(library.add(Store::Settings, record(kMark, "", "{}")).status == Status::Failed);
    CHECK(library.remove(Store::Settings, library.rows(Store::Settings)[0]).status == Status::Failed);

    /* A row of the library itself is handed in, and what else it has stays. */
    CHECK(library.save(Store::Systems, *library.find(Store::Systems, first.uid), fields(R"({"name":"two","uid":"x"})"))
              .status
          == Status::Ok);
    CHECK(on_disk(Store::Systems, uid) == R"({"name":"two","uid":")" + uid + R"(","zNew":[1,{"a":2,"b":1}]})");
    /* What means the same is no change, and is not written. */
    const std::string before = text_at(store_file(Store::Systems));
    const Row two = *library.find(Store::Systems, first.uid);
    {
        const Steps steps([](FileStep step, int /*number*/) {
            CHECK(step != FileStep::Stage);
            return StepFate::Go;
        });
        CHECK(library.save(Store::Systems, two, fields(R"({"name":"two","gainDb":"-1","trunking":0})")).status
              == Status::Ok);
    }
    CHECK(text_at(store_file(Store::Systems)) == before);
    /* Dependent fields follow (settle()). */
    CHECK(library
              .save(Store::Systems, two,
                    fields(R"({"encKeyConfigured":false,"encKeyType":"hex","encKeyValue":"0A0A0B0B0C0C"})"))
              .status
          == Status::Ok);
    CHECK(stored_value(Store::Systems, uid, "encKeyConfigured") == "true");
    /* Too large for a store, or no value at all: nothing is written. */
    Fields wrong;
    wrong[u"zNew"] = dsd_library::Json(3, '[');
    CHECK(library.save(Store::Systems, *library.find(Store::Systems, first.uid), wrong).status == Status::Failed);
    wrong[u"zNew"] = dsd_library::Json(17U << 20, '1');
    CHECK(library.save(Store::Systems, *library.find(Store::Systems, first.uid), wrong).status == Status::Failed);
    CHECK(files_named(".tmp.") == 0);

    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"rr/username":"n"})")).status
          == Status::Ok);
    CHECK(text_at(store_file(Store::Settings)) == R"({"rr/username":"n"})");

    /* The place in the list stays, and a new one comes last. The lock for the lists a session uses is no matter. */
    dsd_managed_file_lock();
    CHECK(library.add(Store::Systems, record(kMark, kSecond, "{}")).status == Status::Ok);
    dsd_managed_file_unlock();
    CHECK(library.save(Store::Systems, *library.find(Store::Systems, first.uid), fields(R"({"name":"three"})")).status
          == Status::Ok);
    CHECK(library.rows(Store::Systems)[0].uid == first.uid);
    const Row gone = library.rows(Store::Systems)[0];
    CHECK(library.remove(Store::Systems, library.rows(Store::Systems)[0]).status == Status::Ok);
    CHECK(library.find(Store::Systems, gone.uid) == nullptr && library.rows(Store::Systems).size() == 1);
    CHECK(library.remove(Store::Systems, gone).status == Status::Ok);
    CHECK(library.save(Store::Systems, gone, fields(R"({"name":"x"})")).status == Status::Deleted);
    CHECK(library.save(Store::Systems, record(kMark, "", "{}"), fields(R"({"name":"x"})")).status == Status::Deleted);
    CHECK(on_disk(Store::Systems, uid).empty());
    return 0;
}

/* ---- Two programs, one record ---- */

struct Group {
    Store store;
    const char* record;
    /* Two edits of one group, of different fields where it has several. */
    const char* mine;
    const char* theirs;
    /* What the first of them is told that the second changed. */
    std::vector<std::string> keys;
};

/* Puts @p text alone into its store, as the record the test is about. */
void
put_record(Store store, const std::string& text) {
    put_text(store_file(store), store == Store::Settings ? text : "[" + text + "]");
}

std::string
uid_in(Store store) {
    return store == Store::Settings ? "" : kSystem;
}

std::string
with_id(Store store, const std::string& record) {
    return store == Store::Settings
               ? record
               : record.substr(0, record.size() - 1) + (record.size() > 2 ? "," : "") + "\"uid\":\"" + kSystem + "\"}";
}

/* The record on the disk after one program alone made both edits. */
std::string
edited_alone(Library* library, Store store, const std::string& record, const std::vector<std::string>& drafts) {
    put_record(store, record);
    CHECK(library->load() == Status::Ok);
    for (const std::string& draft : drafts) {
        CHECK(library->save(store, *library->find(store, wide(uid_in(store))), fields(draft)).status == Status::Ok);
    }
    return text_at(store_file(store));
}

void
check_group(const Peer& peer, Library* library, const Group& group) {
    const Store store = group.store;
    const std::string uid = uid_in(store);
    const std::string record = with_id(store, group.record);
    const std::string mine_alone = edited_alone(library, store, record, {group.mine});
    const std::string theirs_alone = edited_alone(library, store, record, {group.theirs});
    put_record(store, record);
    CHECK(library->load() == Status::Ok);
    const Row opened = *library->find(store, wide(uid));

    /* On the other side alone. */
    CHECK(peer.save(store, uid, group.theirs) == Status::Ok);
    CHECK(text_at(store_file(store)) == theirs_alone);
    CHECK(library->save(store, opened, Fields()).status == Status::Ok);
    CHECK(text_at(store_file(store)) == theirs_alone);
    /* On both. */
    const Saved both = library->save(store, opened, fields(group.mine));
    CHECK(both.status == Status::Clash);
    CHECK(keys_of(both.clashes) == group.keys);
    for (const dsd_library::Clash& clash : both.clashes) {
        CHECK(clash.shown == dsd_library::field_rule(store, clash.key).may_show);
        CHECK(clash.shown || clash.value.empty());
    }
    CHECK(text_at(store_file(store)) == theirs_alone);
    /* To the same. */
    CHECK(library->save(store, opened, fields(group.theirs)).status == Status::Ok);
    CHECK(text_at(store_file(store)) == theirs_alone);
    /* Again on what is there now, which is what a clash leads to. */
    CHECK(library->save(store, *library->find(store, wide(uid)), fields(group.mine)).status == Status::Ok);
    /* Here alone. */
    put_record(store, record);
    CHECK(library->save(store, opened, fields(group.mine)).status == Status::Ok);
    CHECK(text_at(store_file(store)) == mine_alone);
    /* Another field of the same record, which goes with every group. */
    const std::string other = store == Store::Profiles   ? R"({"label":"n"})"
                              : store == Store::Settings ? R"({"tuner/gainDb":11})"
                                                         : R"({"gainDb":11})";
    const std::string merged = edited_alone(library, store, record, {other, group.mine});
    put_record(store, record);
    CHECK(peer.save(store, uid, other) == Status::Ok);
    CHECK(library->save(store, opened, fields(group.mine)).status == Status::Ok);
    CHECK(text_at(store_file(store)) == merged);
}

int
groups() {
    const char* const kSite =
        R"({"decodeFlag":"-f1","freqMhz":"450.1","rrSid":1,"rrSiteId":2,"siteName":"a","chanCsvPath":"/c"})";
    const std::vector<Group> all = {
        {Store::Systems, R"({"host":"h","port":1})", R"({"port":2})", R"({"host":"i","ppm":"3"})", {"host", "ppm"}},
        {Store::Systems,
         R"({"sourceType":"usb"})",
         R"({"rtlSerial":"7"})",
         R"({"sourceType":"airspy"})",
         {"sourceType"}},
        {Store::Systems, R"({"airspy":{"new":1}})", R"({"airspy":{"lna_gain":"1"}})", R"({"biasTee":1})", {"biasTee"}},
        {Store::Systems, R"({"filePath":"/a"})", R"({"filePath":"/b"})", R"({"filePath":"/c"})", {"filePath"}},
        {Store::Systems,
         R"({"decodeFlag":"-f1","radioSettings":{"modulation":"1"}})",
         R"({"decodeFlag":"-fs"})",
         R"({"radioSettings":{"modulation":"2"}})",
         {"radioSettings"}},
        {Store::Systems, kSite, R"({"siteName":"b"})", R"({"avoidSite":true})", {"avoidSite"}},
        {Store::Systems,
         kSite,
         R"({"rrSiteId":3})",
         R"({"siteLat":1.5,"siteLon":2.5,"hasSitePos":true})",
         {"hasSitePos", "siteLat", "siteLon"}},
        {Store::Systems,
         kSite,
         R"({"place":{"states":[{"stid":1}]}})",
         R"({"rrSiteFreqsHz":[450100000]})",
         {"rrSiteFreqsHz"}},
        {Store::Systems,
         R"({"encKeyType":"hex","encKeyValue":"0A0A"})",
         R"({"encKeyValue":"0B0B"})",
         R"({"encForceKey":1})",
         {"encForceKey"}},
        {Store::Systems,
         "{}",
         R"({"keyCsvPath":"/k","keyCsvHex":true})",
         R"({"decryptionProfileUid":"p"})",
         {"decryptionProfileUid"}},
        {Store::Systems, "{}", R"({"name":"a"})", R"({"name":"b"})", {"name"}},
        {Store::Systems, R"({"zNew":1})", R"({"zNew":2})", R"({"zNew":3})", {"zNew"}},
        {Store::ScanLists,
         R"({"sourceType":"rtltcp","host":"h","port":1})",
         R"({"port":2})",
         R"({"host":"i"})",
         {"host"}},
        {Store::ScanLists,
         R"({"entries":[{"uid":"e","freqMhz":"450.1"}]})",
         R"({"isDraft":true})",
         R"({"entries":[{"uid":"e","freqMhz":"451.1"}]})",
         {"entries"}},
        {Store::ScanLists, "{}", R"({"targetSource":"csv","targetsCsvPath":"/t"})", R"({"isDraft":true})", {"isDraft"}},
        {Store::Profiles,
         R"({"label":"l","protocol":"p25","keys":[]})",
         R"({"protocol":"dmr"})",
         R"({"keys":[{"uid":"k"}]})",
         {"keys"}},
        {Store::Settings,
         R"({"explore/host":"h"})",
         R"({"explore/freqMhz":"99.5"})",
         R"({"explore/host":"i"})",
         {"explore/host"}},
        {Store::Settings, "{}", R"({"search/port":7})", R"({"search/sourceType":"usb"})", {"search/sourceType"}},
        {Store::Settings, "{}", R"({"tuner/ppm":7})", R"({"tuner/biasTee":true})", {"tuner/biasTee"}},
        {Store::Settings, "{}", R"({"receiver/choice":"{\"kind\":\"usb\"}"})", R"({"tuner/ppm":3})", {"tuner/ppm"}},
        {Store::Settings, "{}", R"({"rr/appKey":"0A0A"})", R"({"rr/appKey":"0B0B"})", {"rr/appKey"}},
    };
    make_library();
    put_text(store_file(Store::Profiles), R"([{"compiled":{"decryptionProfileRef":"r"},"runtimeRef":"r","uid":"p"}])");
    const Peer peer;
    share();
    Library library(kPatientMs);
    for (const Group& group : all) {
        check_group(peer, &library, group);
        /* From the other side, without the names. */
        put_record(group.store, with_id(group.store, group.record));
        CHECK(library.load() == Status::Ok);
        const Row opened = *library.find(group.store, wide(uid_in(group.store)));
        CHECK(peer.save(group.store, uid_in(group.store), group.mine) == Status::Ok);
        CHECK(library.save(group.store, opened, fields(group.theirs)).status == Status::Clash);
    }
    return 0;
}

/* The groups that clash with each other, in both directions, and some that do not. */
int
groups_together() {
    struct Pair {
        const char* one;
        const char* other;
        bool clash;
    };

    const std::string record =
        with_id(Store::Systems, R"({"decodeFlag":"-f1","freqMhz":"450.1","rrSid":1,"rrSiteId":2,"siteName":"a"})");
    const Pair pairs[] = {
        {R"({"decodeFlag":"-fs"})", R"({"encForceKey":1})", true},
        {R"({"radioSettings":{"squelch":"off"}})", R"({"decryptionProfileUid":"p"})", true},
        {R"({"freqMhz":"451.1"})", R"({"rrSiteId":3})", true},
        {R"({"decodeFlag":"-fs"})", R"({"siteName":"b"})", true},
        {R"({"chanCsvPath":"/c"})", R"({"rrSid":3})", true},
        {R"({"groupCsvPath":"/c"})", R"({"siteName":"b"})", true},
        {R"({"keyCsvPath":"/c"})", R"({"siteName":"b"})", true},
        {R"({"keyCsvHex":true})", R"({"siteName":"b"})", true},
        {R"({"p25BandplanCsvPath":"/c"})", R"({"siteName":"b"})", true},
        {R"({"srcCsvPath":"/c"})", R"({"siteName":"b"})", true},
        {R"({"name":"n"})", R"({"siteName":"b"})", false},
        {R"({"encForceKey":1})", R"({"siteName":"b"})", false},
        {R"({"host":"h"})", R"({"encForceKey":1})", false},
        {R"({"freqMhz":"451.1"})", R"({"groupCsvPath":"/g"})", false},
    };
    make_library();
    put_text(store_file(Store::Profiles), R"([{"compiled":{"decryptionProfileRef":"r"},"runtimeRef":"r","uid":"p"}])");
    const Peer peer;
    share();
    Library library(kPatientMs);
    for (const Pair& pair : pairs) {
        for (const auto& edits : {std::make_pair(pair.one, pair.other), std::make_pair(pair.other, pair.one)}) {
            put_record(Store::Systems, record);
            CHECK(library.load() == Status::Ok);
            const Row opened = *library.find(Store::Systems, wide(kSystem));
            CHECK(peer.save(Store::Systems, kSystem, edits.first) == Status::Ok);
            const std::string theirs = text_at(store_file(Store::Systems));
            const Status status = library.save(Store::Systems, opened, fields(edits.second)).status;
            CHECK(status == (pair.clash ? Status::Clash : Status::Ok));
            CHECK((text_at(store_file(Store::Systems)) == theirs) == pair.clash);
            for (const auto& field : fields(edits.first)) {
                CHECK(stored_value(Store::Systems, kSystem, narrow(field.first))
                      == std::string(field.second.begin(), field.second.end()));
            }
        }
    }
    return 0;
}

/* What only means the same is no change of the other side either, and an edit that says everything again takes nothing
   back. */
int
whole_edit() {
    make_library();
    const Peer peer;
    put_record(Store::Systems,
               with_id(Store::Systems, R"({"decodeFlag":"-f1","gainDb":"30","name":"one","port":"001234",)"
                                       R"("airspy":{"new":1,"serial":""},"radioSettings":{"modulation":"1"}})"));
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row opened = *library.find(Store::Systems, wide(kSystem));
    CHECK(peer.save(Store::Systems, kSystem, R"({"name":"two","hangtime":"3"})") == Status::Ok);
    /* As an editor does that writes every field, in its own spelling and without what it does not know. */
    CHECK(library
              .save(Store::Systems, opened,
                    fields(R"({"decodeFlag":"-ft","gainDb":30,"hangtime":"","name":"one","port":1234,)"
                           R"("airspy":{"serial":""},"radioSettings":{"modulation":"1"}})"))
              .status
          == Status::Ok);
    CHECK(on_disk(Store::Systems, kSystem)
          == with_id(Store::Systems, R"({"airspy":{"new":1,"serial":""},"decodeFlag":"-ft","gainDb":30,"hangtime":"3",)"
                                     R"("name":"two","port":1234,"radioSettings":{"modulation":"1"}})"));
    /* The same that the other side changed, and one more field that stands alone. */
    CHECK(peer.save(Store::Systems, kSystem, R"({"name":"three"})") == Status::Ok);
    CHECK(library
              .save(Store::Systems, *library.find(Store::Systems, wide(kSystem)),
                    fields(R"({"name":"three","gainDb":40})"))
              .status
          == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "gainDb") == "40");
    /* What it does not know of the Airspy settings is no edit of the receiver, which the other side changed. */
    const Row current = *library.find(Store::Systems, wide(kSystem));
    CHECK(peer.save(Store::Systems, kSystem, R"({"ppm":"3"})") == Status::Ok);
    CHECK(library.save(Store::Systems, current, fields(R"({"airspy":{"serial":""},"name":"four"})")).status
          == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "airspy") == R"({"new":1,"serial":""})");
    CHECK(stored_value(Store::Systems, kSystem, "ppm") == "\"3\"");
    /* Entries that a list from a file has had for long, and an edit hands on, do not come back with the other side's
       switch to entries. */
    put_record(Store::ScanLists, R"({"entries":[{"uid":"e"}],"name":"l","targetSource":"csv","targetsCsvPath":"/t",)"
                                 R"("uid":"list"})");
    CHECK(library.load() == Status::Ok);
    const Row list = library.rows(Store::ScanLists)[0];
    CHECK(peer.save(Store::ScanLists, "list", R"({"targetSource":"entries"})") == Status::Ok);
    CHECK(library
              .save(Store::ScanLists, list,
                    fields(R"({"entries":[{"uid":"e"}],"name":"m","targetSource":"csv","targetsCsvPath":"/t"})"))
              .status
          == Status::Ok);
    CHECK(stored_value(Store::ScanLists, "list", "name") == "\"m\"");
    CHECK(stored_value(Store::ScanLists, "list", "entries") == "[]");
    /* But they do when the edit is what switches to them, though the other side's edit has cleared them meanwhile. */
    put_record(Store::ScanLists, R"({"entries":[{"uid":"e"}],"name":"l","targetSource":"csv","targetsCsvPath":"/t",)"
                                 R"("uid":"list"})");
    CHECK(library.load() == Status::Ok);
    const Row dormant = library.rows(Store::ScanLists)[0];
    CHECK(peer.save(Store::ScanLists, "list", R"({"name":"m"})") == Status::Ok);
    CHECK(
        library.save(Store::ScanLists, dormant, fields(R"({"entries":[{"uid":"e"}],"targetSource":"entries"})")).status
        == Status::Ok);
    CHECK(stored_value(Store::ScanLists, "list", "name") == "\"m\"");
    CHECK(stored_value(Store::ScanLists, "list", "entries") == R"([{"uid":"e"}])");
    /* A mode in an older spelling that is only handed on is no new mode, which would end the settings of the old one. */
    put_record(Store::Systems, with_id(Store::Systems, R"({"decodeFlag":"-f1 -mq","name":"one"})"));
    CHECK(library.load() == Status::Ok);
    const Row older = *library.find(Store::Systems, wide(kSystem));
    CHECK(peer.save(Store::Systems, kSystem, R"({"radioSettings":{"modulation":"1"}})") == Status::Ok);
    CHECK(library.save(Store::Systems, older, fields(R"({"decodeFlag":"-f1 -mq","name":"two"})")).status == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "name") == "\"two\"");
    CHECK(stored_value(Store::Systems, kSystem, "radioSettings") == R"({"modulation":"1"})");
    return 0;
}

int
removals() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const std::string record = with_id(Store::Systems, R"({"encKeyValue":"0A0A0B0B0C0C","name":"one"})");
    const auto open = [&]() {
        put_record(Store::Systems, record);
        CHECK(library.load() == Status::Ok);
        return *library.find(Store::Systems, wide(kSystem));
    };
    Row opened = open();
    CHECK(peer.save(Store::Systems, kSystem, R"({"encKeyValue":"0D0D","name":"two"})") == Status::Ok);
    const Saved saved = library.remove(Store::Systems, opened);
    CHECK(saved.status == Status::Clash);
    CHECK(keys_of(saved.clashes) == std::vector<std::string>({"encKeyValue", "name"}));
    CHECK(!saved.clashes[0].shown && saved.clashes[0].value.empty());
    CHECK(saved.clashes[1].shown && saved.clashes[1].value == u"two");
    CHECK(!on_disk(Store::Systems, kSystem).empty());

    opened = open();
    CHECK(peer.save(Store::Systems, kSystem, R"({"lastHeard":1700000000})") == Status::Ok);
    CHECK(library.remove(Store::Systems, opened).status == Status::Ok);
    CHECK(text_at(store_file(Store::Systems)) == "[]");

    opened = open();
    CHECK(peer.remove(Store::Systems, kSystem) == Status::Ok);
    CHECK(library.save(Store::Systems, opened, fields(R"({"name":"x"})")).status == Status::Deleted);
    CHECK(library.remove(Store::Systems, opened).status == Status::Ok);
    CHECK(text_at(store_file(Store::Systems)) == "[]");
    return 0;
}

/* A record belongs to the library it was read from, whatever was loaded since. */
int
other_library() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row opened = *library.find(Store::Systems, wide(kSystem));
    for (const bool loaded_between : {false, true}) {
        put_text(at("library" SEP "mark"), kMark);
        CHECK(library.load() == Status::Ok);
        put_text(at("library" SEP "mark"), kOtherMark);
        CHECK(library.changed(false));
        CHECK(!loaded_between || library.load() == Status::Ok);
        CHECK(library.save(Store::Systems, opened, fields(R"({"name":"x"})")).status == Status::OtherLibrary);
        CHECK(library.remove(Store::Systems, opened).status == Status::OtherLibrary);
        CHECK(library.add(Store::Systems, record(kMark, kSecond, "{}")).status == Status::OtherLibrary);
        CHECK(library.add(Store::Systems, record("", kSecond, "{}")).status == Status::OtherLibrary);
        CHECK(text_at(store_file(Store::Systems)) == kPlain && files_named(".tmp.") == 0);
    }
    CHECK(library.save(Store::Systems, *library.find(Store::Systems, wide(kSystem)), fields(R"({"name":"x"})")).status
          == Status::Ok);
    /* Replaced after the edit was worked out. */
    const Row current = *library.find(Store::Systems, wide(kSystem));
    const Steps steps([](FileStep step, int /*number*/) {
        if (step == FileStep::Close) {
            put_text(at("library" SEP "mark"), kMark);
        }
        return StepFate::Go;
    });
    CHECK(library.save(Store::Systems, current, fields(R"({"name":"y"})")).status == Status::OtherLibrary);
    CHECK(stored_value(Store::Systems, kSystem, "name") == "\"x\"");
    return 0;
}

/* ---- Two programs at one moment ---- */

Saved
save_while(Library* library, const Row& opened, const std::string& draft, const std::function<void()>& meanwhile) {
    return change_while([&]() { return library->save(Store::Systems, opened, fields(draft)); }, meanwhile);
}

int
races() {
    make_library();
    const Peer peer;
    share();
    Library library(kPatientMs);
    const auto open = [&]() {
        put_text(store_file(Store::Systems), kPlain);
        CHECK(library.load() == Status::Ok);
        return *library.find(Store::Systems, wide(kSystem));
    };
    /* Another field, another record, the same field, and no record any more. */
    CHECK(save_while(&library, open(), R"({"name":"mine"})",
                     [&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"gainDb":7})") == Status::Ok); })
              .status
          == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "gainDb") == "7");
    CHECK(stored_value(Store::Systems, kSystem, "name") == "\"mine\"");
    CHECK(save_while(&library, open(), R"({"name":"mine"})",
                     [&]() { CHECK(peer.add(Store::Systems, kSecond, R"({"name":"theirs"})") == Status::Ok); })
              .status
          == Status::Ok);
    CHECK(stored_value(Store::Systems, kSecond, "name") == "\"theirs\"" && library.rows(Store::Systems).size() == 2);
    CHECK(save_while(&library, open(), R"({"name":"mine"})",
                     [&]() { CHECK(peer.save(Store::Systems, kSystem, R"({"name":"theirs"})") == Status::Ok); })
              .status
          == Status::Clash);
    CHECK(stored_value(Store::Systems, kSystem, "name") == "\"theirs\"");
    CHECK(library.find(Store::Systems, wide(kSystem))->fields == fields(on_disk(Store::Systems, kSystem)));
    CHECK(save_while(&library, open(), R"({"name":"mine"})",
                     [&]() { CHECK(peer.remove(Store::Systems, kSystem) == Status::Ok); })
              .status
          == Status::Deleted);
    CHECK(text_at(store_file(Store::Systems)) == "[]");
    /* One that waits for nobody tries once more after that too; after the second time it is told. */
    Library prompt(0);
    for (const int times : {1, 2}) {
        (void)open();
        CHECK(prompt.load() == Status::Ok);
        const Row shown = *prompt.find(Store::Systems, wide(kSystem));
        int saved = 0;
        const Steps steps([&](FileStep step, int /*number*/) {
            if (step == FileStep::Lock && saved < times) {
                ++saved;
                const std::string draft = R"({"gainDb":)" + std::to_string(saved) + "}";
                CHECK(peer.save(Store::Systems, kSystem, draft.c_str()) == Status::Ok);
            }
            return StepFate::Go;
        });
        const Status came_to = prompt.save(Store::Systems, shown, fields(R"({"name":"mine"})")).status;
        CHECK(saved == times && came_to == (times == 1 ? Status::Ok : Status::Busy));
        CHECK(stored_value(Store::Systems, kSystem, "name") == (times == 1 ? "\"mine\"" : "\"one\""));
    }
    /* The other order: the later one works on what the first one saved. */
    Row opened = open();
    CHECK(library.save(Store::Systems, opened, fields(R"({"name":"mine"})")).status == Status::Ok);
    CHECK(peer.save(Store::Systems, kSystem, R"({"gainDb":7})") == Status::Ok);
    CHECK(stored_value(Store::Systems, kSystem, "name") == "\"mine\"");
    CHECK(stored_value(Store::Systems, kSystem, "gainDb") == "7");
    CHECK(files_named(".tmp.") == 0);

    /* Somebody who saves again and again cannot keep this one for ever, nor make it write over what it has not seen. */
    Library hasty(50);
    opened = open();
    int count = 0;
    int base = 0;
    const Steps steps([&](FileStep step, int /*number*/) {
        if (step == FileStep::Close) {
            CHECK(peer.save(Store::Systems, kSystem, "{\"gainDb\":" + std::to_string(base + ++count % 40) + "}")
                  == Status::Ok);
        }
        return StepFate::Go;
    });
    CHECK(hasty.save(Store::Systems, opened, fields(R"({"name":"mine"})")).status == Status::Busy);
    CHECK(count > 0 && stored_value(Store::Systems, kSystem, "name") == "\"one\"" && files_named(".tmp.") == 0);
    /* The thread that decodes tries once. */
    dsd_managed_session_begin();
    dsd_managed_session_running(1);
    count = 0;
    base = 50; /* another gain than any before */
    CHECK(library.load() == Status::Ok);
    CHECK(
        library.save(Store::Systems, *library.find(Store::Systems, wide(kSystem)), fields(R"({"name":"mine"})")).status
        == Status::Busy);
    CHECK(count == 1);
    dsd_managed_session_running(0);
    dsd_managed_session_end();
    return 0;
}

int
busy() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    const Peer peer;
    share();
    Library library(20);
    CHECK(library.load() == Status::Ok);
    const Row* const row = library.find(Store::Systems, wide(kSystem));
    CHECK(row != nullptr && library.is_complete(Store::Systems));
    peer.hold_lock();
    /* A save tells as well that the library could not be read. */
    CHECK(library.save(Store::Systems, *row, fields(R"({"name":"x"})")).status == Status::Busy);
    CHECK(library.reading() == Status::Busy && !library.is_complete(Store::Systems));
    CHECK(library.load() == Status::Busy);
    CHECK(library.find(Store::Systems, wide(kSystem)) == row); /* what was read before stays */
    CHECK(library.save(Store::Systems, *row, fields(R"({"name":"x"})")).status == Status::Busy);
    CHECK(library.save(Store::Systems, *row, Fields()).status == Status::Busy);
    CHECK(!library.changed(true));
    CHECK(text_at(store_file(Store::Systems)) == kPlain && files_named(".tmp.") == 0);
    CHECK(Library(20).load() == Status::Busy);
    /* The thread that decodes does not wait at all. */
    Library patient(kPatientMs);
    dsd_managed_session_begin();
    dsd_managed_session_running(1);
    const int before = library_folder_waits();
    CHECK(patient.load() == Status::Busy);
    CHECK(patient.save(Store::Systems, *row, fields(R"({"name":"x"})")).status == Status::Busy);
    CHECK(library_folder_waits() == before);
    dsd_managed_session_running(0);
    peer.let_go();
    dsd_managed_session_end();
    CHECK(library.save(Store::Systems, *row, fields(R"({"name":"x"})")).status == Status::Ok);
    CHECK(library.reading() == Status::Ok && library.is_complete(Store::Systems));
    return 0;
}

int
changes() {
    make_library();
    const Peer peer;
    put_text(store_file(Store::Systems), kPlain);
    share();
    Library library(kPatientMs);
    CHECK(library.changed(false));
    CHECK(library.load() == Status::Ok);
    CHECK(!library.changed(false) && !library.changed(true));
    CHECK(library.save(Store::Settings, library.rows(Store::Settings)[0], fields(R"({"tuner/ppm":1})")).status
          == Status::Ok);
    CHECK(!library.changed(false) && !library.changed(true));
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles}) {
        CHECK(peer.add(store, kSecond, "{}") == Status::Ok);
        CHECK(library.changed(false) && library.changed(true));
        CHECK(library.load() == Status::Ok && library.find(store, wide(kSecond)) != nullptr);
        CHECK(!library.changed(false) && !library.changed(true));
    }
#if !DSD_PLATFORM_WIN_NATIVE
    /* Written over in place with as many bytes, at the same time as far as the file says. */
    const std::string path = store_file(Store::Systems);
    struct stat st = {};
    CHECK(::stat(path.c_str(), &st) == 0);
    std::string text = text_at(path);
    text.replace(text.find("one"), 3, "two");
    std::FILE* const fp = std::fopen(path.c_str(), "r+b");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fflush(fp) == 0);
#if defined(__APPLE__)
    const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
#else
    const struct timespec times[2] = {st.st_atim, st.st_mtim};
#endif
    CHECK(::futimens(::fileno(fp), times) == 0 && std::fclose(fp) == 0);
    CHECK(!library.changed(false));
    CHECK(library.changed(true));
#endif
    return 0;
}

/* ---- What a stopped program left ---- */

int
stay() {
    share();
    CHECK(dsd_test_mark_set(marks(), "stays") == 0);
    CHECK(dsd_test_mark_await(marks(), "go") == 0);
    return 0;
}

int
look() {
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    return files_named(".tmp.");
}

int
look_not_private() {
    library_folder_private_answer(-1);
    return look();
}

int
leftovers() {
    make_library();
    dsd_test_process* const other = start_part("stay", "");
    CHECK(dsd_test_mark_await(marks(), "stays") == 0);
    put_text(store_file(Store::Systems) + ".tmp.0a0b0c", "[");
    put_text(store_file(Store::Settings) + ".tmp.0a0b0c", "{");
    put_text(at("library" SEP "mark.tmp.0a0b0c"), kMark);
    CHECK(run_part("look", "") == 3); /* the other one may be writing them */
    CHECK(dsd_test_mark_set(marks(), "go") == 0);
    CHECK(dsd_test_process_wait(other) == 0);
    library_folder_await_slots();
    CHECK(run_part("look", "") == 1); /* the mark is not this one's to clear */
    CHECK(!is_there(store_file(Store::Systems) + ".tmp.0a0b0c") && is_there(at("library" SEP "mark.tmp.0a0b0c")));
    dsd_test_mark_clear(marks(), "stays");
    dsd_test_mark_clear(marks(), "go");
    return 0;
}

/* Only what is left of a store goes, and only from a folder of the library's own. */
int
leftovers_elsewhere() {
    const std::string left = store_file(Store::Systems) + ".tmp.0aB1c2";
    make_library();
    put_text(left, "[");
    const std::vector<std::string> others = {
        at("library" SEP "other.json.tmp.0aB1c2"), store_file(Store::Systems) + ".tmp.0aB1c",
        store_file(Store::Systems) + ".tmp.0aB1c2d", store_file(Store::Systems) + ".tmp.0aB1-2",
        store_file(Store::Systems) + ".old.tmp.0aB1c2"};
    for (const std::string& other : others) {
        put_text(other, "mine");
    }
    CHECK(run_part("look-not-private", "") == 6);
#if !DSD_PLATFORM_WIN_NATIVE
    const std::string real = at("library.real");
    CHECK(::rename(at("library").c_str(), real.c_str()) == 0);
    if (library_folder_link(real.c_str(), at("library").c_str()) != 0) {
        CHECK(run_part("look", "") == 6);
        CHECK(dsd_remove_file(at("library").c_str()) == 0);
    }
    CHECK(::rename(real.c_str(), at("library").c_str()) == 0);
#endif
    CHECK(run_part("look", "") == 5 && !is_there(left));
    return 0;
}

/* A program that others cannot see to be running writes nothing: they would take it for a leftover. */
int
no_slot() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    put_text(at("library.sessions"), "no folder");
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row row = library.rows(Store::Systems)[0];
    const auto save = [&]() { return library.save(Store::Systems, row, fields(R"({"name":"x"})")).status; };
    {
        const Steps steps([](FileStep step, int /*number*/) {
            CHECK(step != FileStep::Stage);
            return StepFate::Go;
        });
        CHECK(save() == Status::ReadOnly);
    }
    const std::string left = at("imports" SEP "gone.csv.rr");
    put_text(left, kOwnRecord);
    CHECK(library.remove_left_records() == Status::ReadOnly && is_there(left));
    CHECK(dsd_managed_has_slot() == 0 && dsd_managed_refusal()[0] != '\0');
    CHECK(dsd_remove_file(at("library.sessions").c_str()) == 0);
    CHECK(save() == Status::Ok && dsd_managed_has_slot() == 1); /* no session began, and nothing was loaded again */
    CHECK(library.remove_left_records() == Status::Ok && !is_there(left));
    return 0;
}

/* Another program held the lock when this one started. It is not kept from saving for that. */
int
slot_later() {
    make_library();
    put_text(store_file(Store::Systems), kPlain);
    const Peer peer;
    peer.hold_lock();
    share();
    CHECK(dsd_managed_has_slot() == 0);
    peer.let_go();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok && dsd_managed_has_slot() == 1);
    CHECK(library.save(Store::Systems, library.rows(Store::Systems)[0], fields(R"({"name":"x"})")).status
          == Status::Ok);
    return 0;
}

/* ---- What is said ---- */

int
nothing_secret() {
    const char* const kSecrets[] = {"0A0A0B0B0C0C", "0D0D0E0E0F0F", "0B0B0C0C0D0D"};
    make_library();
    const Peer peer;
    put_record(Store::Systems, with_id(Store::Systems, R"({"encKeyType":"hex","encKeyValue":"0A0A0B0B0C0C"})"));
    put_text(store_file(Store::Profiles), R"([{"uid":"p","directValue":"0A0A0B0B0C0C"},5])");
    put_text(store_file(Store::Settings), R"({"rr/appKey":"0A0A0B0B0C0C","zNew":"0A0A0B0B0C0C"})");
    dsd_neo_log_set_tap(keep_log, nullptr);
    share();
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok);
    const Row system = *library.find(Store::Systems, wide(kSystem));
    const Row settings = library.rows(Store::Settings)[0];
    CHECK(peer.save(Store::Systems, kSystem, R"({"encKeyValue":"0D0D0E0E0F0F","extraArgs":"0D0D0E0E0F0F"})")
          == Status::Ok);
    CHECK(peer.save(Store::Settings, "", R"({"rr/appKey":"0D0D0E0E0F0F","zNew":"0D0D0E0E0F0F"})") == Status::Ok);
    std::vector<Saved> all;
    all.push_back(
        library.save(Store::Systems, system, fields(R"({"encKeyValue":"0B0B0C0C0D0D","extraArgs":"0B0B0C0C0D0D"})")));
    all.push_back(library.remove(Store::Systems, system));
    all.push_back(
        library.save(Store::Settings, settings, fields(R"({"rr/appKey":"0B0B0C0C0D0D","zNew":"0B0B0C0C0D0D"})")));
    std::string said;
    for (const Saved& saved : all) {
        CHECK(saved.status == Status::Clash && saved.clashes.size() == 2);
        for (const dsd_library::Clash& clash : saved.clashes) {
            CHECK(!clash.shown);
            said += narrow(clash.value);
        }
    }
    CHECK(library.save(Store::Profiles, *library.find(Store::Profiles, u"p"), fields(R"({"label":"l"})")).status
          == Status::Ok);
    {
        const Steps steps([](FileStep step, int /*number*/) {
            errno = EIO;
            return step == FileStep::Write || step == FileStep::Read ? StepFate::Fail : StepFate::Go;
        });
        CHECK(library.add(Store::Systems, record(kMark, "", R"({"encKeyValue":"0B0B0C0C0D0D"})")).status
              == Status::Failed);
        CHECK(library.load() == Status::CannotRead);
    }
    dsd_neo_log_set_tap([](dsd_neo_log_level_t, const char*, void*) {}, nullptr);
    CHECK(g_log.find("decryption_profiles.json") != std::string::npos);
    for (const char* const secret : kSecrets) {
        const bool shown = (said + g_log).find(secret) != std::string::npos;
        CHECK(!shown);
    }
    return 0;
}

/* ---- The cases ---- */

struct Named {
    const char* name;
    int (*run)();
};

const Named kCases[] = {{"unshared", unshared},
                        {"no_locks", no_locks},
                        {"broken_locks", broken_locks},
                        {"private_folder", private_folder},
                        {"no_rights", no_rights},
                        {"not_private", not_private},
                        {"no_library", no_library},
                        {"no_right", no_right},
                        {"never_made", never_made},
                        {"replaced_beside", replaced_beside},
                        {"replaced_at_first", replaced_at_first},
                        {"replaced_while_staged", replaced_while_staged},
                        {"states", states},
                        {"damaged", damaged},
                        {"missing_ids", missing_ids},
                        {"records", records},
                        {"groups", groups},
                        {"groups_together", groups_together},
                        {"whole_edit", whole_edit},
                        {"removals", removals},
                        {"other_library", other_library},
                        {"races", races},
                        {"busy", busy},
                        {"changes", changes},
                        {"leftovers", leftovers},
                        {"leftovers_elsewhere", leftovers_elsewhere},
                        {"no_slot", no_slot},
                        {"slot_later", slot_later},
                        {"nothing_secret", nothing_secret},
                        {"stops", stops},
                        {"stops_damaged", stops_damaged},
                        {"failures", failures},
                        {"failures_damaged", failures_damaged},
                        {"failures_reading", failures_reading},
                        {"failures_of_two", failures_of_two},
                        {"open_elsewhere", open_elsewhere},
                        {"memory", memory},
                        {"profiles", profiles},
                        {"profile_removal", profile_removal},
                        {"files", files},
                        {"attached_list", attached_list},
                        {"added_together", added_together},
                        {"pins", pins},
                        {"heard_and_started", heard_and_started},
                        {"removed_files", removed_files},
                        {"removed_agreed", removed_agreed},
                        {"removed_spellings", removed_spellings},
                        {"removed_lists", removed_lists},
                        {"removed_bundles", removed_bundles},
                        {"removed_unreadable", removed_unreadable},
                        {"removed_changed", removed_changed},
                        {"removed_in_use", removed_in_use},
                        {"removed_names", removed_names},
                        {"removed_made", removed_made},
                        {"removed_key_files", removed_key_files},
                        {"removed_damaged", removed_damaged},
                        {"removed_modes", removed_modes},
                        {"removed_left", removed_left},
                        {"removed_left_named", removed_left_named},
                        {"removed_left_twins", removed_left_twins},
                        {"removed_left_bundles", removed_left_bundles},
                        {"removed_left_many", removed_left_many},
                        {"removed_races", removed_races},
                        {"removed_stops", removed_stops},
                        {"removed_failures", removed_failures},
                        {"removed_uncertain", removed_uncertain},
                        {"removed_times", removed_times},
                        {"names_handed", names_handed},
                        {"adding_twice", adding_twice},
                        {"adding_what_is_here", adding_what_is_here},
                        {"adding_files", adding_files},
                        {"adding_beside", adding_beside},
                        {"adding_stops", adding_stops},
                        {"adding_failures", adding_failures},
                        {"adding_told_failed", adding_told_failed},
                        {"adding_refused", adding_refused},
                        {"adding_memory", adding_memory},
                        {"saved_all", saved_all},
                        {"edited_again", edited_again},
                        {"picked_for_field", picked_for_field},
                        {"picked_untold", picked_untold},
                        {"added_again", added_again},
                        {"needed_systems", needed_systems},
                        {"start_holding", start_holding},
                        {"protected_recordings", protected_recordings},
                        {"owners_told", owners_told},
                        {"owners_no_lock", owners_no_lock},
                        {"losses_noted", losses_noted},
                        {"losses_again", losses_again},
                        {"losses_written", losses_written},
                        {"losses_known", losses_known},
                        {"losses_unknown", losses_unknown},
                        {"losses_stopped", losses_stopped},
                        {"losses_without_room", losses_without_room},
                        {"losses_of_ids", losses_of_ids},
                        {"losses_accepted", losses_accepted},
                        {"losses_accepted_halfway", losses_accepted_halfway},
                        {"losses_of_settings", losses_of_settings},
                        {"folder_changed_meanwhile", folder_changed_meanwhile},
                        {"folder_held", folder_held},
                        {"folder_looked_at", folder_looked_at},
                        {"folder_names", folder_names},
                        {"folder_once_a_run", folder_once_a_run},
                        {"folder_shared_with", folder_shared_with},
                        {"notices_of_making", notices_of_making},
                        {"notices_told", notices_told},
                        {"notices_of_losses", notices_of_losses},
                        {"notices_fit", notices_fit},
                        {"notices_go_on", notices_go_on},
                        {"notices_of_owners", notices_of_owners},
                        {"notices_of_no_lists", notices_of_no_lists},
                        {"notices_of_own_lists", notices_of_own_lists},
                        {"notices_in_c", notices_in_c},
                        {"sentences", sentences},
                        {"session_started", session_started},
                        {"session_settings", session_settings},
                        {"session_refused", session_refused},
                        {"session_changed", session_changed},
                        {"session_profile", session_profile},
                        {"session_without_folders", session_without_folders},
                        {"session_path_expands", session_path_expands},
                        {"session_path_bytes", session_path_bytes},
                        {"session_bootstrap_fails", session_bootstrap_fails},
                        {"session_config", session_config},
                        {"session_memory", session_memory},
                        {"session_scan", session_scan},
                        {"session_scan_file", session_scan_file},
                        {"session_scan_used", session_scan_used},
                        {"session_scan_meant", session_scan_meant},
                        {"session_scan_refused", session_scan_refused},
                        {"session_scan_changed", session_scan_changed},
                        {"session_scan_memory", session_scan_memory},
                        {"listed", listed},
                        {"told_apart", told_apart},
                        {"looks", looks},
                        {"obstacles", obstacles},
                        {"scan_obstacles", scan_obstacles},
                        {"setup_kept", setup_kept},
                        {"setup_record", setup_record},
                        {"setup_not_kept", setup_not_kept},
                        {"setup_differences", setup_differences},
                        {"setup_saved", setup_saved},
                        {"setup_saved_as_compared", setup_saved_as_compared},
                        {"setup_for_all_systems", setup_for_all_systems},
                        {"setup_paths", setup_paths},
                        {"import_saved", import_saved},
                        {"import_saved_on_input", import_saved_on_input},
                        {"import_saved_antenna_power", import_saved_antenna_power},
                        {"import_saved_receiver_options", import_saved_receiver_options},
                        {"import_saved_as_installed", import_saved_as_installed},
                        {"import_saved_alone", import_saved_alone},
                        {"import_saved_in_session", import_saved_in_session},
                        {"asked_for", asked_for},
                        {"replacing_all", replacing_all},
                        {"replacing_refused", replacing_refused},
                        {"replacing_no_slot", replacing_no_slot},
                        {"replacing_beside", replacing_beside},
                        {"replacing_stops", replacing_stops},
                        {"replacing_failures", replacing_failures},
                        {"replacing_told_failed", replacing_told_failed},
                        {"replacing_memory", replacing_memory},
                        {"start_first", start_first},
                        {"start_config_folder", start_config_folder},
                        {"start_reasons", start_reasons},
                        {"start_maker_fails", start_maker_fails},
                        {"start_others_run", start_others_run},
                        {"start_stuck", start_stuck},
                        {"start_no_locks", start_no_locks},
                        {"start_disk_full", start_disk_full},
                        {"start_memory", start_memory},
                        {"start_not_ours", start_not_ours},
                        {"start_not_known", start_not_known},
                        {"start_restless", start_restless},
                        {"start_moves", start_moves},
                        {"start_busy", start_busy},
                        {"start_waits", start_waits},
                        {"start_deleted", start_deleted},
                        {"start_stays_out", start_stays_out},
                        {"start_owner_told", start_owner_told},
                        {"start_owner_untold", start_owner_untold},
                        {"start_dots", start_dots},
                        {"start_stray_file", start_stray_file},
                        {"start_old_lists_changed", start_old_lists_changed},
                        {"start_only_joins", start_only_joins},
                        {"start_probe", start_probe},
                        {"start_pairs", start_pairs},
                        {"start_beside_a_service", start_beside_a_service},
                        {"start_brought_back", start_brought_back},
                        {"start_replaced_removed", start_replaced_removed},
                        {"start_read_only", start_read_only},
                        {"start_reader", start_reader},
                        {"start_in_c", start_in_c},
                        {"start_both_at_once", start_both_at_once},
                        {"start_stopped", start_stopped},
                        {"start_stopped_replacing", start_stopped_replacing},
                        {"start_killed", start_killed},
                        {"start_terminal_made", start_terminal_made},
                        {"start_terminal_changed", start_terminal_changed},
                        {"start_terminal_nothing", start_terminal_nothing},
                        {"start_terminal_wrong", start_terminal_wrong},
                        {"start_terminal_leaves", start_terminal_leaves},
                        {"start_terminal_in_c", start_terminal_in_c},
                        {"start_terminal_reasons", start_terminal_reasons},
                        {"start_terminal_disk_full", start_terminal_disk_full},
                        {"start_terminal_memory", start_terminal_memory},
                        {"start_terminal_killed", start_terminal_killed},
                        {"start_terminal_both_at_once", start_terminal_both_at_once},
                        {"window_made", window_made},
                        {"window_pairs", window_pairs},
                        {"window_mended", window_mended},
                        {"window_making", window_making},
                        {"window_nothing", window_nothing},
                        {"window_again", window_again},
                        {"window_antenna_power", window_antenna_power},
                        {"window_same_imports", window_same_imports},
                        {"window_reasons", window_reasons},
                        {"window_memory", window_memory},
                        {"window_killed", window_killed},
                        {"window_both_at_once", window_both_at_once}};

const Named kParts[] = {
    {"peer", be_peer}, {"stay", stay}, {"look", look}, {"look-not-private", look_not_private}, {"swap", swap}};

/* Removes the library's files, the marks and the folders. */
void
clean_up() {
    start_clean_up();
    window_clean_up();
    for (const char* const folder : {"imports" SEP ".staging", "imports" SEP "bundles", "before", "other"}) {
        (void)dsd_remove_tree(at(folder).c_str());
    }
    for (const char* const folder : {"staged", "staged-2"}) {
        (void)dsd_remove_tree(in_temporary(folder).c_str());
    }
    for (const char* const mark : {"go", "done", "order", "answer", "stays", "swap", "away", "waits"}) {
        dsd_test_mark_clear(marks(), mark);
    }
    library_folder_wipe();
}

} // namespace

static int
run(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--second") == 0) {
        library_folder_in(argv[3]);
        for (const Named& part : kParts) {
            if (std::strcmp(argv[2], part.name) == 0) {
                return part.run();
            }
        }
        int rc = -1;
        for (int (*const more)(const std::string&, const std::string&) :
             {faults_part, removal_part, adding_part, start_part_of, window_part}) {
            rc = rc >= 0 ? rc : more(argv[2], argv[4]);
        }
        return rc;
    }
    for (const Named& test : kCases) {
        if (argc == 2 && std::strcmp(argv[1], test.name) == 0) {
            library_folder_make("dsd_neo_library");
            const int rc = library_folder_has_locks() ? test.run()
                                                      : library_folder_not_checked("locks: this file system has none");
            clean_up();
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

} // namespace library_checks

int
main(int argc, char** argv) {
    return library_checks::run(argc, argv);
}
