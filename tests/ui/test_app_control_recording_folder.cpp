// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The folder a session records into (dsd-neo/app_control/recording_folder.h), between starts of one program and
 * between two real programs. One case per run, named by the first argument; "--second <part> <folder> <word>" is how a
 * case starts this program again. UI_QT_RECORDING_FOLDER has the same folders with the window's own store.
 *
 * Locks, new folders and each step of writing folder.json go through the test, which can have them fail or let
 * something happen just before (tests/CMakeLists.txt).
 */

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <new>
#include <set>
#include <stdint.h>
#include <string>
#include <thread>
#include <vector>

#include "library_files.h"
#include "recording_folder_host.h"
#include "second_process.h"
#include "stored_record_checks.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace {

using dsd_library::FileStep;
using dsd_library::StepFate;

using Answer = dsd_app_recording_answer;

constexpr const char* kUid = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr const char* kFirst = "Site A (0a0b0c0d)";

int run(int argc, char** argv);
std::string g_word; /* the second program's last argument */

/* ---- The folder ---- */

std::string
root() {
    return std::string(host_dir()) + "/data/Call recordings";
}

std::string
at(const std::string& name) {
    return root() + "/" + name;
}

bool
is_there(const std::string& path) {
    return dsd_path_exists_nofollow(path.c_str()) == 1;
}

void
put_text(const std::string& path, const std::string& text) {
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wb");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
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

std::string
marker(const std::string& name, const std::string& uid = kUid) {
    return R"({"kind":"saved","name":")" + name + R"(","uid":")" + uid + "\"}\n";
}

/* A folder of the root with @p json in its folder.json; none with "". */
void
make(const std::string& name, const std::string& json) {
    (void)dsd_mkdir((std::string(host_dir()) + "/data").c_str(), 0700);
    (void)dsd_mkdir(root().c_str(), 0700);
    CHECK(dsd_mkdir(at(name).c_str(), 0700) == 0);
    if (!json.empty()) {
        put_text(at(name) + "/folder.json", json);
    }
}

using Names = std::vector<std::string>;

int
add_name(const char* name, void* user) {
    static_cast<Names*>(user)->push_back(name);
    return 0;
}

Names
folders() {
    Names out;
    CHECK(dsd_dir_list_folders(root().c_str(), add_name, &out) == 0);
    std::sort(out.begin(), out.end());
    return out;
}

Names
files_in(const std::string& name) {
    Names out;
    CHECK(dsd_dir_list(at(name).c_str(), add_name, &out) == 0);
    std::sort(out.begin(), out.end());
    return out;
}

void
start_empty() {
    host_remove((std::string(host_dir()) + "/data").c_str());
}

/* ---- A program that starts sessions ---- */

/* A start with the folder it got, "" for none. It gives the folder back at every way out but the one into a session. */
struct Start {
    explicit Start(const char* name = "Site A", const char* uid = kUid, const char* kind = "saved")
        : answer(dsd_app_recording_folder(root().c_str(), kind, uid, name, &hold)), error(errno) {
        const std::string path = dsd_app_recording_hold_path(hold);
        CHECK((hold != nullptr) == (answer <= DSD_APP_RECORDING_UNLOCKED));
        CHECK(hold == nullptr || path.compare(0, root().size() + 1, root() + "/") == 0);
        folder = hold != nullptr ? path.substr(root().size() + 1) : "";
    }

    ~Start() { end(); }

    Start(const Start&) = delete;
    Start& operator=(const Start&) = delete;

    void
    end() {
        dsd_app_recording_hold_release(&hold);
    }

    dsd_app_recording_hold* hold = nullptr;
    Answer answer;
    int error;
    std::string folder;
};

/* A session takes the start's hold when it is accepted, and gives it back at the end of its thread, which is when its
   last upload is through. */
class Session {
  public:
    /* False: there is no thread for it, and the folder is the start's again. */
    bool
    accept(Start* start, bool has_thread) {
        dsd_app_recording_hold* const hold = start->hold;
        start->hold = nullptr;
        if (!has_thread) {
            start->hold = hold;
            return false;
        }
        m_thread = std::thread([hold]() {
            dsd_app_recording_hold* mine = hold;
            CHECK(dsd_test_mark_await(host_dir(), "uploads-done") == 0);
            dsd_app_recording_hold_release(&mine);
        });
        return true;
    }

    void
    join() {
        m_thread.join();
    }

  private:
    std::thread m_thread;
};

/* ---- The other program ---- */

dsd_test_process*
start_second(const char* part, const std::string& word = "") {
    const char* const args[] = {"--second", part, host_dir(), word.c_str(), nullptr};
    dsd_test_process* const second = dsd_test_process_start(run, args);
    CHECK(second != nullptr);
    return second;
}

void
set_mark(const char* name) {
    CHECK(dsd_test_mark_set(host_dir(), name) == 0);
}

void
await_mark(const char* name) {
    CHECK(dsd_test_mark_await(host_dir(), name) == 0);
    dsd_test_mark_clear(host_dir(), name);
}

/* It holds a folder from "holds" to "let-go", and says which. */
int
part_hold() {
    const Start start;
    put_text(std::string(host_dir()) + "/told", start.folder);
    set_mark("holds");
    await_mark("let-go");
    return start.answer;
}

std::string
second_folder() {
    await_mark("holds");
    return text_at(std::string(host_dir()) + "/told");
}

int
let_go(dsd_test_process* second) {
    set_mark("let-go");
    return dsd_test_process_wait(second);
}

/* What a program that is gone held can be had, after a moment on Windows. */
void
await_free(const std::string& folder) {
    const uint64_t start_ms = dsd_realtime_mono_ms();
    for (;;) {
        dsd_app_recording_hold* hold = nullptr;
        const Answer answer = dsd_app_recording_folder_hold(at(folder).c_str(), &hold);
        dsd_app_recording_hold_release(&hold);
        if (answer == DSD_APP_RECORDING_LOCKED) {
            return;
        }
        CHECK(answer == DSD_APP_RECORDING_BUSY && dsd_realtime_mono_ms() - start_ms < DSD_TEST_TURN_LIMIT_MS);
        dsd_sleep_ms(5);
    }
}

/* ---- Cases ---- */

int
case_names() {
    const std::string long_name = "123456789 123456789 123456789 123456789 1234567";

    const struct {
        const char* kind;
        const char* uid;
        std::string name;
        const char* folder;
        const char* json;
    } rows[] = {
        {"saved", kUid, "Site A", kFirst,
         R"({"kind":"saved","name":"Site A","uid":"0a0b0c0d-0000-4000-8000-000000000001"})"},
        {"scan", "ab", "", "Scan list (ab)", R"({"kind":"scan","name":"","uid":"ab"})"},
        {"saved", "abc", " ./. ", "_ (abc)", R"({"kind":"saved","name":" ./. ","uid":"abc"})"},
        {"saved", "abcd", " .. ", "System (abcd)", R"({"kind":"saved","name":" .. ","uid":"abcd"})"},
        {"saved", "..", "a:b*c?\"<>|\\\x7F\t", "a_b_c________",
         R"({"kind":"saved","name":"a:b*c?\"<>|\\)"
         "\x7F"
         R"(\t","uid":".."})"},
        {"saved", "cut", long_name + " .x", "123456789 123456789 123456789 123456789 1234567 (cut)", nullptr},
        {"saved", "pair", long_name + "\xF0\x9F\x93\xBB", "123456789 123456789 123456789 123456789 1234567 (pair)",
         nullptr},
        {"saved", "blank", long_name.substr(1) + " \xF0\x9F\x93\xBB",
         "23456789 123456789 123456789 123456789 1234567 (blank)", nullptr},
        {"saved", "u", "\xE3\x80\x80Zo\xC3\xAB \xF0\x9F\x93\xBB\xC2\xA0", "Zo\xC3\xAB \xF0\x9F\x93\xBB (u)", nullptr},
        {"explore", kUid, "Site A", "Explore", R"({"kind":"explore","name":"Explore","uid":"explore"})"},
    };

    for (const auto& row : rows) {
        start_empty();
        const Start start(row.name.c_str(), row.uid, row.kind);
        if (start.folder != row.folder) {
            DSD_FPRINTF(stderr, "\"%s\" got \"%s\"\n", row.name.c_str(), start.folder.c_str());
        }
        CHECK(start.answer == DSD_APP_RECORDING_LOCKED && start.folder == row.folder);
        CHECK(row.json == nullptr || text_at(at(row.folder) + "/folder.json") == std::string(row.json) + "\n");
        CHECK(files_in(row.folder) == Names({"folder.json", "recordings.lock"}));
        CHECK(text_at(at(row.folder) + "/recordings.lock").empty());
    }
    start_empty();
    const Start saved_without_uid("Site A", "", "saved");
    const Start search("x", "y", "search");
    const Start nothing(nullptr, nullptr, nullptr);
    CHECK(saved_without_uid.folder == "Explore" && search.folder == "Explore 2" && nothing.folder == "Explore 3");
    return 0;
}

/* The first free one by name, each start its own, and what is given back is had again. */
int
case_order() {
    Start one;
    Start two;
    Start three;
    CHECK(one.folder == kFirst && two.folder == "Site A (0a0b0c0d) 2" && three.folder == "Site A (0a0b0c0d) 3");
    CHECK(Start("Site B", "0a0b0c0d-other").folder == "Site B (0a0b0c0d)");
    CHECK(Start("Site A", "0a0b0c0d-other").folder == "Site B (0a0b0c0d)"); /* it only has another name now */
    CHECK(text_at(at("Site B (0a0b0c0d)") + "/folder.json") == marker("Site A", "0a0b0c0d-other"));
    three.end();
    two.end();
    two.end();
    {
        const Start again;
        CHECK(again.folder == "Site A (0a0b0c0d) 2");
        const Start next;
        CHECK(next.folder == "Site A (0a0b0c0d) 3");
    }
    /* A new name: the folders stay, one after the other gets it, and a new one begins with it. */
    const Start renamed("Zone");
    CHECK(renamed.folder == "Site A (0a0b0c0d) 2");
    CHECK(text_at(at(renamed.folder) + "/folder.json") == marker("Zone"));
    CHECK(text_at(at("Site A (0a0b0c0d) 3") + "/folder.json") == marker("Site A"));
    const Start other("Zone");
    const Start made("Zone");
    CHECK(other.folder == "Site A (0a0b0c0d) 3" && made.folder == "Zone (0a0b0c0d)");
    one.end();
    /* By name, not by number: "10" comes before "2". An empty name changes nothing. */
    make("Site A (0a0b0c0d) 10", marker("Tenth"));
    const Start first("");
    const Start tenth("");
    CHECK(first.folder == kFirst && tenth.folder == "Site A (0a0b0c0d) 10");
    CHECK(text_at(at(tenth.folder) + "/folder.json") == marker("Tenth"));
    CHECK(files_in(tenth.folder) == Names({"folder.json", "recordings.lock"}));
    return 0;
}

/* More than the hundred the window stops at. */
int
case_many() {
    make(kFirst, "");
    for (int number = 2; number <= 100; ++number) {
        make(std::string(kFirst) + " " + std::to_string(number), "");
    }
    CHECK(Start().folder == "Site A (0a0b0c0d) 101");
    return 0;
}

/* A start gives back its own folder at every way out, and nobody else's. */
int
case_attempts() {
    Session session;
    {
        Start start;
        CHECK(session.accept(&start, true));
        start.end(); /* it has nothing any more */
    }
    { /* refused, or superseded, while the session runs */
        const Start refused;
        CHECK(refused.folder == "Site A (0a0b0c0d) 2");
        const Start superseding;
        CHECK(superseding.folder == "Site A (0a0b0c0d) 3");
    }
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    { /* no thread for its session */
        Start start;
        Session none;
        CHECK(!none.accept(&start, false) && start.folder == "Site A (0a0b0c0d) 2");
    }
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    Start next; /* asked for while the session still uploads, and used after it has ended */
    CHECK(next.folder == "Site A (0a0b0c0d) 2");
    set_mark("uploads-done");
    session.join();
    CHECK(Start().folder == kFirst);
    CHECK(Start().folder == kFirst);
    Session second;
    CHECK(second.accept(&next, true));
    second.join();
    dsd_test_mark_clear(host_dir(), "uploads-done");
    CHECK(folders().size() == 3);
    return 0;
}

/* Threads that all start at once, with locks and without. */
int
case_threads() {
    constexpr int kThreads = 6;
    for (const int lock_error : {0, ENOTSUP}) {
        host_fail_locks(lock_error);
        for (int round = 0; round < 10; ++round) {
            const std::string uid = std::to_string(round);
            std::vector<dsd_app_recording_hold*> holds(kThreads);
            std::vector<std::thread> threads;
            threads.reserve(holds.size());
            for (auto& hold : holds) {
                threads.emplace_back([&hold, &uid]() {
                    (void)dsd_app_recording_folder(root().c_str(), "saved", uid.c_str(), "Site A", &hold);
                });
            }
            for (std::thread& thread : threads) {
                thread.join();
            }
            std::set<std::string> paths;
            for (auto& hold : holds) {
                CHECK(hold != nullptr);
                paths.insert(dsd_app_recording_hold_path(hold));
                dsd_app_recording_hold_release(&hold);
            }
            CHECK(paths.size() == kThreads);
        }
        start_empty();
    }
    return 0;
}

/* Whether another program could have the folder @p name now. */
bool
is_free(const std::string& name) {
    dsd_file_lock* lock = nullptr;
    const dsd_file_lock_status status = dsd_file_lock_take(at(name + "/recordings.lock").c_str(), 0, 0, &lock);
    dsd_file_lock_release(lock);
    CHECK(status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_BUSY);
    return status == DSD_FILE_LOCK_OK;
}

Answer
share(const std::string& name, dsd_app_recording_hold** hold) {
    return dsd_app_recording_folder_share(at(name).c_str(), hold);
}

/* Several hands on one hold: the folder is free when the last one is off it, whoever began. */
int
case_shared() {
    dsd_app_recording_hold* one = nullptr;
    dsd_app_recording_hold* two = nullptr;
    {
        Start session;
        CHECK(session.folder == kFirst && share(kFirst, &one) == DSD_APP_RECORDING_LOCKED);
        CHECK(share(kFirst, &two) == DSD_APP_RECORDING_LOCKED);
        dsd_app_recording_hold_release(&two);
        session.end();
        CHECK(!is_free(kFirst) && std::string(dsd_app_recording_hold_path(one)) == at(kFirst));
        CHECK(Start().folder == "Site A (0a0b0c0d) 2");
        CHECK(share(kFirst, &two) == DSD_APP_RECORDING_LOCKED);
        dsd_app_recording_hold_release(&one);
        CHECK(!is_free(kFirst));
        dsd_app_recording_hold_release(&two);
        CHECK(is_free(kFirst) && Start().folder == kFirst);
    }
    /* Without a session it is a hold of its own. */
    CHECK(share(kFirst, &one) == DSD_APP_RECORDING_LOCKED && !is_free(kFirst));
    dsd_app_recording_hold_release(&one);
    CHECK(is_free(kFirst));
    /* A start only asks for the lock, which another program has. */
    dsd_file_lock* other = nullptr;
    CHECK(dsd_file_lock_take(at(std::string(kFirst) + "/recordings.lock").c_str(), 0, 0, &other) == DSD_FILE_LOCK_OK);
    static Answer answer;
    host_before_lock([]() {
        dsd_app_recording_hold* hold = nullptr;
        answer = share(kFirst, &hold);
        CHECK(hold == nullptr);
    });
    CHECK(dsd_app_recording_folder_hold(at(kFirst).c_str(), &one) == DSD_APP_RECORDING_BUSY);
    CHECK(answer == DSD_APP_RECORDING_BUSY && share(kFirst, &one) == DSD_APP_RECORDING_BUSY && one == nullptr);
    dsd_file_lock_release(other);
    /* A session has it without a lock, and there is none for anybody else either. */
    host_fail_locks(ENOTSUP);
    {
        const Start session;
        CHECK(session.answer == DSD_APP_RECORDING_UNLOCKED && share(kFirst, &one) == DSD_APP_RECORDING_BUSY);
    }
    CHECK(share(kFirst, &one) == DSD_APP_RECORDING_UNLOCKED && one == nullptr);
    host_fail_locks(EIO);
    CHECK(share(kFirst, &one) == DSD_APP_RECORDING_LOCK_BROKEN && errno == EIO && one == nullptr);
    host_fail_locks(0);
    CHECK(share("none", &one) == DSD_APP_RECORDING_FAILED && errno == ENOENT && one == nullptr);
    CHECK(dsd_app_recording_folder_share(nullptr, &one) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_folder_share(at(kFirst).c_str(), nullptr) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(is_free(kFirst));
    return 0;
}

/* A new folder can be shared once it is finished, and not before: the start may still have to take it back. */
int
case_shared_new() {
    static Answer answer;
    static bool fails;
    for (const bool last_step_fails : {true, false}) {
        fails = last_step_fails;
        answer = DSD_APP_RECORDING_FAILED;
        dsd_library::step_hook_for_test([](FileStep step, const char* /*path*/) {
            if (step != FileStep::Replace) {
                return StepFate::Go;
            }
            dsd_app_recording_hold* hold = nullptr;
            answer = share(kFirst, &hold);
            dsd_app_recording_hold_release(&hold);
            errno = ENOSPC;
            return fails ? StepFate::Fail : StepFate::Go;
        });
        const Start start;
        dsd_library::step_hook_for_test(nullptr);
        CHECK(answer == DSD_APP_RECORDING_BUSY && is_there(at(kFirst)) != fails);
        CHECK(start.answer == (fails ? DSD_APP_RECORDING_DISK_FULL : DSD_APP_RECORDING_LOCKED));
    }
    const Start start;
    dsd_app_recording_hold* hold = nullptr;
    CHECK(share(start.folder, &hold) == DSD_APP_RECORDING_LOCKED); /* the first one is given back by now */
    CHECK(std::string(dsd_app_recording_hold_path(hold)) == at(start.folder));
    dsd_app_recording_hold_release(&hold);
    host_remove(at("Site A (0a0b0c0d) 2").c_str());
    const Start made;
    CHECK(made.folder == "Site A (0a0b0c0d) 2" && share(made.folder, &hold) == DSD_APP_RECORDING_LOCKED);
    dsd_app_recording_hold_release(&hold);
    /* A path that is too long is that before anything else, also when it leads to a folder that is held. */
    std::string longer = root();
    while (longer.size() < DSD_APP_RECORDING_PATH_MAX) {
        longer += "/.";
    }
    CHECK(dsd_app_recording_folder_share((longer + "/" + kFirst).c_str(), &hold) == DSD_APP_RECORDING_FAILED);
    CHECK(errno == ENAMETOOLONG && hold == nullptr);
    return 0;
}

/* Threads that take and give back a hand while sessions come and go: nobody else has it while one is on it. */
int
case_shared_threads() {
    make(kFirst, marker("Site A"));
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([]() {
            for (int round = 0; round < 300; ++round) {
                dsd_app_recording_hold* hold = nullptr;
                const Answer answer = share(kFirst, &hold);
                CHECK(answer == DSD_APP_RECORDING_LOCKED || answer == DSD_APP_RECORDING_BUSY);
                CHECK((hold != nullptr) == (answer == DSD_APP_RECORDING_LOCKED));
                CHECK(hold == nullptr || (!is_free(kFirst) && dsd_app_recording_hold_path(hold) == at(kFirst)));
                dsd_app_recording_hold_release(&hold);
            }
        });
    }
    for (int round = 0; round < 300; ++round) {
        dsd_app_recording_hold* session = nullptr;
        (void)dsd_app_recording_folder_hold(at(kFirst).c_str(), &session);
        dsd_app_recording_hold_release(&session);
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    CHECK(is_free(kFirst) && Start().folder == kFirst);
    return 0;
}

int
case_other_program() {
    dsd_test_process* const second = start_second("hold");
    CHECK(second_folder() == kFirst);
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder_hold(at(kFirst).c_str(), &hold) == DSD_APP_RECORDING_BUSY && hold == nullptr);
    {
        const Start mine;
        CHECK(mine.answer == DSD_APP_RECORDING_LOCKED && mine.folder == "Site A (0a0b0c0d) 2");
    }
    /* Each of them is tried once: nobody waits for a session to end. */
    host_fail_mkdir(-1, 0);
    CHECK(Start().folder == "Site A (0a0b0c0d) 2" && host_waits() == 0 && host_mkdirs() == 0);
    CHECK(let_go(second) == DSD_APP_RECORDING_LOCKED);
    await_free(kFirst);
    CHECK(Start().folder == kFirst);
    return 0;
}

int
part_two_when_told() {
    await_mark("go");
    const Start one;
    const Start two;
    put_text(std::string(host_dir()) + "/told", one.folder + "|" + two.folder);
    set_mark("holds");
    return 0;
}

/* What a start gives back is free for the other program, and what this program's other starts have is not. */
int
case_given_back() {
    for (const int gone : {0, 1, 2}) {
        start_empty();
        dsd_test_process* const second = start_second("two-when-told");
        Start starts[3];
        const std::string given = starts[gone].folder;
        starts[gone].end();
        set_mark("go");
        CHECK(second_folder() == given + "|Site A (0a0b0c0d) 4");
        CHECK(dsd_test_process_wait(second) == 0);
    }
    return 0;
}

int
case_killed() {
    dsd_test_process* const second = start_second("hold");
    CHECK(second_folder() == kFirst);
    put_text(at(kFirst) + "/recordings.jsonl", "a line\n");
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    CHECK(dsd_test_process_kill(second) == 0);
    await_free(kFirst);
    const Start mine;
    CHECK(mine.folder == kFirst && text_at(at(kFirst) + "/recordings.jsonl") == "a line\n");
    return 0;
}

/* It stops for good before the step in its last argument. */
int
part_stop() {
    dsd_library::step_hook_for_test([](FileStep step, const char* /*path*/) {
        const bool here = (step == FileStep::Stage && g_word == "stage")
                          || (step == FileStep::Replace && g_word == "replace")
                          || (step == FileStep::SyncFolder && g_word == "sync");
        if (here) {
            set_mark("stopped");
            (void)dsd_test_mark_await(host_dir(), "never");
        }
        return StepFate::Go;
    });
    const Start start;
    return start.answer;
}

/* Stopped while it makes a folder, which others find held as soon as they can find it, and killed then. */
int
case_killed_making() {
    for (const char* const step : {"stage", "replace", "sync"}) {
        const bool named = std::strcmp(step, "sync") == 0;
        start_empty();
        dsd_test_process* const second = start_second("stop", step);
        await_mark("stopped");
        CHECK((text_at(at(kFirst) + "/folder.json") == marker("Site A")) == named);
        CHECK(Start().folder == "Site A (0a0b0c0d) 2");
        CHECK(dsd_test_process_kill(second) == 0);
        await_free(kFirst);
        /* One without a folder.json is nobody's, as everywhere: its number is lost, nothing else. */
        CHECK(Start().folder == (named ? kFirst : "Site A (0a0b0c0d) 2"));
        CHECK(folders().size() == 2);
    }
    return 0;
}

/* Two programs that ask at the same moment for an owner that has no folder yet. */
constexpr int kRounds = 40;

std::string
ask_at_once(int round, const char* mine, const char* theirs) {
    const std::string number = std::to_string(round);
    set_mark((mine + number).c_str());
    CHECK(dsd_test_mark_await(host_dir(), (theirs + number).c_str()) == 0);
    const Start start("Site A", number.c_str());
    CHECK(start.answer == DSD_APP_RECORDING_LOCKED);
    set_mark((std::string(mine) + "has" + number).c_str());
    CHECK(dsd_test_mark_await(host_dir(), (std::string(theirs) + "has" + number).c_str()) == 0);
    return start.folder;
}

int
part_at_once() {
    std::string told;
    for (int round = 0; round < kRounds; ++round) {
        told += ask_at_once(round, "b", "a") + "\n";
    }
    put_text(std::string(host_dir()) + "/told", told);
    return 0;
}

int
case_at_once() {
    make("none", ""); /* so that the root is there */
    dsd_test_process* const second = start_second("at-once");
    Names mine;
    for (int round = 0; round < kRounds; ++round) {
        mine.push_back(ask_at_once(round, "a", "b"));
    }
    CHECK(dsd_test_process_wait(second) == 0);
    const std::string told = text_at(std::string(host_dir()) + "/told");
    std::size_t begin = 0;
    for (int round = 0; round < kRounds; ++round) {
        const std::size_t end = told.find('\n', begin);
        const std::string theirs = told.substr(begin, end - begin);
        const std::string first = "Site A (" + std::to_string(round) + ")";
        CHECK(std::set<std::string>({mine[round], theirs}) == std::set<std::string>({first, first + " 2"}));
        begin = end + 1;
    }
    CHECK(folders().size() == 2 * kRounds + 1);
    return 0;
}

int
part_hold_when_told() {
    await_mark("go");
    return part_hold();
}

/* Each moment at which another program can come in between. It is started before: fork() in the middle of a start would
   hand it this program's list of holds. */
int
case_in_between() {
    const auto second_takes_one = []() {
        set_mark("go");
        CHECK(second_folder() == kFirst);
    };
    make("none", "");
    /* It makes the folder first. */
    dsd_test_process* second = start_second("hold-when-told");
    host_before_mkdir(second_takes_one);
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    CHECK(let_go(second) == DSD_APP_RECORDING_LOCKED);
    /* It takes the folder that was just found free. */
    await_free(kFirst);
    second = start_second("hold-when-told");
    host_before_lock(second_takes_one);
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    CHECK(let_go(second) == DSD_APP_RECORDING_LOCKED);
    await_free(kFirst);
    /* The folder is gone, or is another's, by the time it is held. */
    host_before_lock([]() { host_remove(at(kFirst).c_str()); });
    CHECK(Start().folder == "Site A (0a0b0c0d) 2" && !is_there(at(kFirst)));
    host_before_lock([]() { put_text(at("Site A (0a0b0c0d) 2") + "/folder.json", marker("Site A", "other")); });
    CHECK(Start().folder == kFirst);
    CHECK(text_at(at("Site A (0a0b0c0d) 2") + "/folder.json") == marker("Site A", "other"));
    return 0;
}

int
part_hold_without_locks() {
    host_fail_locks(ENOTSUP);
    return part_hold();
}

/* A file system without locks: this program's sessions stay apart, and the other program's cannot be told. */
int
case_no_locks() {
    dsd_test_process* const second = start_second("hold-without-locks");
    CHECK(second_folder() == kFirst);
    host_fail_locks(ENOTSUP);
    {
        Start one;
        const Start two;
        CHECK(one.answer == DSD_APP_RECORDING_UNLOCKED && one.folder == kFirst);
        CHECK(two.answer == DSD_APP_RECORDING_UNLOCKED && two.folder == "Site A (0a0b0c0d) 2");
        dsd_app_recording_hold* hold = nullptr;
        CHECK(dsd_app_recording_folder_hold(at(kFirst).c_str(), &hold) == DSD_APP_RECORDING_BUSY && hold == nullptr);
        one.end();
        CHECK(dsd_app_recording_folder_hold(at(kFirst).c_str(), &hold) == DSD_APP_RECORDING_UNLOCKED);
        CHECK(hold == nullptr);
        CHECK(Start().folder == kFirst); /* that question left nothing held */
        /* The same root spelled another way. */
        const Start again;
        dsd_app_recording_hold* spelled = nullptr;
        CHECK(dsd_app_recording_folder((root() + "/../Call recordings//").c_str(), "saved", kUid, "Site A", &spelled)
              == DSD_APP_RECORDING_UNLOCKED);
        CHECK(std::strstr(dsd_app_recording_hold_path(spelled), "Site A (0a0b0c0d) 3") != nullptr);
        dsd_app_recording_hold_release(&spelled);
    }
    CHECK(let_go(second) == DSD_APP_RECORDING_UNLOCKED);
    return 0;
}

/* Every failure ends the search with its answer, and no other number is tried. */
StepFate
fail_step(FileStep step, const char* /*path*/) {
    static const char* const kSteps[] = {"stage", "write", "sync", "close", "replace"};
    static const FileStep kFails[] = {FileStep::Stage, FileStep::Write, FileStep::Sync, FileStep::Close,
                                      FileStep::Replace};
    for (std::size_t i = 0; i < 5; ++i) {
        if (g_word == kSteps[i] && step == kFails[i]) {
            errno = ENOSPC;
            return step == FileStep::Close ? StepFate::DoneButFails : StepFate::Fail;
        }
    }
    return StepFate::Go;
}

void
expect_failure(int error, Answer answer, Answer lock_answer) {
    /* 1 to 3: the root, the folder above it and the root again; 4: the owner's folder. */
    for (const int nth : {1, 4}) {
        start_empty();
        host_fail_mkdir(nth, error);
        const Start start;
        CHECK(start.answer == answer && start.error == error && host_mkdirs() == nth);
        host_fail_mkdir(0, 0);
    }
    CHECK(folders().empty());
    host_fail_locks(error);
    for (const bool there : {false, true}) {
        if (there) {
            host_remove(at(kFirst).c_str());
            make(kFirst, marker("Site A"));
        }
        host_fail_mkdir(-1, 0);
        const Start start;
        CHECK(start.answer == lock_answer && start.error == error && host_mkdirs() == (there ? 0 : 1));
        /* A new folder goes where no lock works. In doubt it stays: somebody else may have the lock file in it. */
        CHECK(folders() == (there || error != EIO ? Names({kFirst}) : Names()));
        host_fail_mkdir(0, 0);
    }
    host_fail_locks(0);
}

int
case_failures() {
    expect_failure(EACCES, DSD_APP_RECORDING_DENIED, DSD_APP_RECORDING_DENIED);
    expect_failure(EROFS, DSD_APP_RECORDING_DENIED, DSD_APP_RECORDING_DENIED);
    expect_failure(ENOSPC, DSD_APP_RECORDING_DISK_FULL, DSD_APP_RECORDING_DISK_FULL);
    expect_failure(EIO, DSD_APP_RECORDING_FAILED, DSD_APP_RECORDING_LOCK_BROKEN);
    dsd_library::step_hook_for_test(fail_step);
    for (const char* const step : {"stage", "write", "sync", "close", "replace"}) {
        g_word = step;
        start_empty();
        {
            const Start start;
            CHECK(start.answer == DSD_APP_RECORDING_DISK_FULL && start.error == ENOSPC && folders().empty());
        }
        /* A folder that is there takes no file either. That its new name cannot be put in place is no reason to stop.
           */
        make(kFirst, marker("Old"));
        const Answer expected = g_word == "replace" ? DSD_APP_RECORDING_LOCKED : DSD_APP_RECORDING_DISK_FULL;
        CHECK(Start("Site A").answer == expected);
        CHECK(Start("Old").answer == expected);
        CHECK(folders() == Names({kFirst}) && files_in(kFirst) == Names({"folder.json", "recordings.lock"}));
        CHECK(text_at(at(kFirst) + "/folder.json") == marker("Old"));
    }
    dsd_library::step_hook_for_test(nullptr);
    CHECK(Start().folder == kFirst); /* and nothing is held any more */
    return 0;
}

/* Whose a folder is, as the window reads it: one that is nobody's is left alone, and only its name is taken. */
int
case_markers() {
    const std::string much(70000, ' ');
    const Names nobodys = {
        "",
        "{",
        "[]",
        "{}",
        R"({"uid":7})",
        R"({"uid":""})",
        marker("Site A", "other"),
        marker("Site A") + much,
        R"({"uid":")" + std::string(kUid) + R"(","x":1e999})",
    };
    for (const std::string& json : nobodys) {
        start_empty();
        make(kFirst, json);
        CHECK(Start().folder == "Site A (0a0b0c0d) 2");
        CHECK(files_in(kFirst) == (json.empty() ? Names() : Names({"folder.json"})));
        CHECK(json.empty() || text_at(at(kFirst) + "/folder.json") == json);
    }
    start_empty();
    make(kFirst, "");
    CHECK(dsd_mkdir((at(kFirst) + "/folder.json").c_str(), 0700) == 0);
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    /* By the uid alone, however it is written, and wherever the folder got its name. */
    start_empty();
    make("moved by hand", "\xEF\xBB\xBF{ \"uid\" : \"0a0b0c0d-0000-4000-8000-00000000000\\u0031\", \"kind\": 3 }");
    CHECK(Start().folder == "moved by hand");
    CHECK(text_at(at("moved by hand") + "/folder.json") == marker("Site A"));
    /* A file has the name. */
    start_empty();
    make("none", "");
    put_text(at(kFirst), "");
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    return 0;
}

/* Moves the owner's first folder away, as a user can, and puts one of somebody else in its place. False on Windows
   while a file in it is open. */
bool g_moved = false;

void
move_away() {
    g_moved = std::rename(at(kFirst).c_str(), at("moved").c_str()) == 0;
    if (g_moved) {
        make(kFirst, marker("Theirs", "other"));
    }
}

/* A folder is the thing on the disk: a name that leads to another one by now is not given. */
int
case_moved() {
    static FileStep at_step;
    for (const FileStep step : {FileStep::Stage, FileStep::Close, FileStep::SyncFolder}) {
        for (const bool there : {false, true}) {
            start_empty();
            make("none", "");
            if (there) {
                make(kFirst, marker("Old"));
            }
            at_step = step;
            dsd_library::step_hook_for_test([](FileStep now, const char* /*path*/) {
                if (now == at_step) {
                    dsd_library::step_hook_for_test(nullptr);
                    move_away();
                }
                return StepFate::Go;
            });
            const Start start;
            CHECK(g_moved || start.folder == kFirst);
            CHECK(!g_moved || start.folder == (there ? "Site A (0a0b0c0d) 2" : ""));
            CHECK(!g_moved || start.answer == (there ? DSD_APP_RECORDING_LOCKED : DSD_APP_RECORDING_FAILED));
            /* Before folder.json goes in there is a last look, so what is theirs stays. */
            CHECK(!g_moved || step == FileStep::SyncFolder
                  || text_at(at(kFirst) + "/folder.json") == marker("Theirs", "other"));
        }
    }
    /* Between the look at a folder and its lock. */
    start_empty();
    make(kFirst, marker("Site A"));
    host_before_lock(move_away);
    CHECK(Start().folder == "Site A (0a0b0c0d) 2" && g_moved);
    dsd_app_recording_hold* hold = nullptr;
    host_remove(at("moved").c_str());
    host_before_lock(move_away);
    CHECK(dsd_app_recording_folder_hold(at(kFirst).c_str(), &hold) == DSD_APP_RECORDING_FAILED && hold == nullptr);
    /* Without locks: a folder this program has under another name now is not given again. */
    start_empty();
    host_fail_locks(ENOTSUP);
    const Start held;
    CHECK(std::rename(at(kFirst).c_str(), at("moved").c_str()) == 0);
    CHECK(Start().folder == kFirst);
    return 0;
}

dsd_file_lock* g_other = nullptr;

/* What was made for a start that fails is taken back, but not from somebody who has it by then. */
int
case_taken_back() {
    make("none", "");
    host_before_lock([]() {
        CHECK(dsd_file_lock_take(at(std::string(kFirst) + "/recordings.lock").c_str(), 0, 0, &g_other)
              == DSD_FILE_LOCK_OK);
    });
    CHECK(Start().answer == DSD_APP_RECORDING_FAILED);
    CHECK(files_in(kFirst) == Names({"recordings.lock"}));
    dsd_file_lock_release(g_other);
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
#if !DSD_PLATFORM_WIN_NATIVE
    /* The new folder is moved away while its folder.json is written, and an empty one is there: that is not removed. */
    dsd_library::step_hook_for_test([](FileStep step, const char* /*path*/) {
        if (step == FileStep::Close) {
            dsd_library::step_hook_for_test(nullptr);
            CHECK(std::rename(at("Site C (third)").c_str(), at("moved").c_str()) == 0);
            CHECK(dsd_mkdir(at("Site C (third)").c_str(), 0700) == 0);
        }
        return StepFate::Go;
    });
    CHECK(Start("Site C", "third").answer == DSD_APP_RECORDING_FAILED);
    CHECK(is_there(at("Site C (third)")) && is_there(at("moved/recordings.lock")));
    host_remove(at("Site C (third)").c_str());
    host_remove(at("moved").c_str());
#endif
    /* Too little memory half way. */
    dsd_library::step_hook_for_test(
        [](FileStep /*step*/, const char* /*path*/) -> StepFate { throw std::bad_alloc(); });
    {
        const Start start("Site B", "other");
        CHECK(start.answer == DSD_APP_RECORDING_FAILED && start.error == ENOMEM);
    }
    dsd_library::step_hook_for_test(nullptr);
    CHECK(folders() == Names({kFirst, "Site A (0a0b0c0d) 2", "none"}));
#if !DSD_PLATFORM_WIN_NATIVE
    /* A folder its owner cannot enter; an administrator can. */
    const mode_t before = umask(0100);
    const Answer answer = Start("Site B", "other").answer;
    (void)umask(before);
    CHECK(answer == DSD_APP_RECORDING_LOCKED
          || (answer == DSD_APP_RECORDING_DENIED && !is_there(at("Site B (other)"))));
#endif
    return 0;
}

/* Names and ids that would come out as something else. */
int
case_texts() {
    const std::string much(70000, 'n');
    const std::string cut = std::string(48, 'n') + " (0a0b0c0d)";
    {
        const Start start(much.c_str());
        CHECK(start.answer == DSD_APP_RECORDING_FAILED && start.error == EFBIG && folders().empty());
    }
    make(kFirst, marker("Site A"));
    CHECK(Start(much.c_str()).folder == kFirst && !is_there(at(cut)));
    CHECK(text_at(at(kFirst) + "/folder.json") == marker("Site A"));
    for (const char* const uid : {"\xFE", "0a\xFF", "\xEF\xBB\xBF", "\xEF\xBB\xBFz", "\xED\xA0\x80"}) {
        const Start start("Site B", uid);
        CHECK(start.answer == DSD_APP_RECORDING_FAILED && start.error == EINVAL && folders() == Names({kFirst}));
        CHECK(Start("Site B", uid, "explore").folder == "Explore"); /* where it does not count */
        host_remove(at("Explore").c_str());
    }
    CHECK(Start("Site B", "\xEF\xBF\xBD").folder == "Site B (\xEF\xBF\xBD)");
    /* A name that begins with a mark: the dot before it is cut off. */
    {
        const std::string marked = Start(".\xEF\xBB\xBFZ", "marked").folder;
        CHECK(marked == "\xEF\xBB\xBFZ (marked)" && Start(".\xEF\xBB\xBFZ", "marked").folder == marked);
    }
#if defined(__linux__)
    make("A \xFF", marker("Site A"));
    CHECK(Start().folder == kFirst);
#endif
    return 0;
}

int
case_links() {
    const std::string elsewhere = std::string(host_dir()) + "/elsewhere";
    const std::string link = std::string(host_dir()) + "/link";
    CHECK(dsd_mkdir(elsewhere.c_str(), 0700) == 0);
    if (!host_link(elsewhere.c_str(), link.c_str(), 1)) {
        return host_not_checked("links: there can be none here");
    }
    put_text(elsewhere + "/folder.json", marker("Site A"));
    make("none", "");
    /* The owner's folder is a link: it is not followed, and its name is not gone round. */
    CHECK(host_link(elsewhere.c_str(), at(kFirst).c_str(), 1) == 1);
    {
        const Start start;
        CHECK(start.answer == DSD_APP_RECORDING_LINK && start.error == ELOOP);
    }
    CHECK(folders() == Names({"none"}) && !is_there(elsewhere + "/recordings.lock"));
    host_remove(at(kFirst).c_str());
#if !DSD_PLATFORM_WIN_NATIVE
    /* It became one after it was listed. Windows moves no folder with an open file in it, which its folder.json is
       then. */
    make(kFirst, marker("Site A"));
    make("Site A (0a0b0c0d) 2", marker("Site A"));
    static std::string to;
    to = elsewhere;
    dsd_library::step_hook_for_test([](FileStep /*step*/, const char* /*path*/) {
        dsd_library::step_hook_for_test(nullptr);
        CHECK(std::rename(at(kFirst).c_str(), at("moved").c_str()) == 0);
        CHECK(host_link(to.c_str(), at(kFirst).c_str(), 1) == 1);
        return StepFate::Go;
    });
    CHECK(Start().folder == "Site A (0a0b0c0d) 2" && !is_there(elsewhere + "/recordings.lock"));
    host_remove(at("moved").c_str());
    host_remove(at("Site A (0a0b0c0d) 2").c_str());
#else
    CHECK(host_link(elsewhere.c_str(), at(kFirst).c_str(), 1) == 1);
#endif
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder_hold(at(kFirst).c_str(), &hold) == DSD_APP_RECORDING_LINK && hold == nullptr);
    CHECK(!is_there(elsewhere + "/recordings.lock"));
    /* One that is there under another number is used, as the window does. */
    make("Site A (0a0b0c0d) 2", marker("Site A"));
    CHECK(Start().folder == "Site A (0a0b0c0d) 2");
    /* A link for its lock file. */
    host_remove(at("Site A (0a0b0c0d) 2/recordings.lock").c_str());
    CHECK(host_link((elsewhere + "/lock").c_str(), at("Site A (0a0b0c0d) 2/recordings.lock").c_str(), 0) == 1);
    CHECK(Start().answer == DSD_APP_RECORDING_LINK && !is_there(elsewhere + "/lock"));
    /* The user may have the whole root elsewhere, but not nowhere. */
    CHECK(dsd_app_recording_folder(link.c_str(), "saved", "other", "Site B", &hold) == DSD_APP_RECORDING_LOCKED);
    CHECK(is_there(elsewhere + "/Site B (other)/folder.json"));
    dsd_app_recording_hold_release(&hold);
    host_remove(elsewhere.c_str());
    CHECK(dsd_app_recording_folder(link.c_str(), "saved", "other", "Site B", &hold) == DSD_APP_RECORDING_LINK);
    CHECK(hold == nullptr && !is_there(elsewhere));
    return 0;
}

int
case_arguments() {
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder(nullptr, "", "", "", &hold) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_folder("", "", "", "", &hold) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_folder(root().c_str(), "", "", "", nullptr) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(!is_there(root()));
    CHECK(dsd_app_recording_folder_hold(nullptr, &hold) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_folder_hold(root().c_str(), nullptr) == DSD_APP_RECORDING_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_folder_hold(root().c_str(), &hold) == DSD_APP_RECORDING_FAILED && errno == ENOENT);
    CHECK(hold == nullptr && *dsd_app_recording_hold_path(nullptr) == '\0');
    dsd_app_recording_hold_release(&hold);
    dsd_app_recording_hold_release(nullptr);
    /* The root is no folder. */
    CHECK(dsd_mkdir((std::string(host_dir()) + "/data").c_str(), 0700) == 0);
    put_text(root(), "");
    CHECK(Start().answer == DSD_APP_RECORDING_FAILED && text_at(root()).empty());
    /* The program's own limit, whatever the system takes: said before anything is looked for. */
    std::string deep = std::string(host_dir()) + "/none";
    while (deep.size() < DSD_APP_RECORDING_PATH_MAX) {
        deep += "/" + std::string(90, 'd');
    }
    CHECK(dsd_app_recording_folder_hold(deep.c_str(), &hold) == DSD_APP_RECORDING_FAILED && errno == ENAMETOOLONG);
    /* As deep as it goes with the files in it, which macOS counts. */
#if defined(__APPLE__)
    constexpr std::size_t kFiles = 40;
#else
    constexpr std::size_t kFiles = 0;
#endif
    deep.resize(DSD_APP_RECORDING_PATH_MAX - 10 - kFiles);
    std::replace(deep.end() - 2, deep.end(), '/', 'd');
    CHECK(dsd_app_recording_folder(deep.c_str(), "explore", "", "", &hold) == DSD_APP_RECORDING_LOCKED);
    dsd_app_recording_hold* second = nullptr;
    if (kFiles == 0) { /* "Explore 2" is too long: refused, and not made again at each start */
        CHECK(dsd_app_recording_folder(deep.c_str(), "explore", "", "", &second) == DSD_APP_RECORDING_FAILED);
        CHECK(errno == ENAMETOOLONG && second == nullptr && !is_there(deep + "/Explore 2"));
    }
    dsd_app_recording_hold_release(&hold);
    CHECK(dsd_app_recording_folder(deep.c_str(), "explore", "", "", &hold) == DSD_APP_RECORDING_LOCKED);
    dsd_app_recording_hold_release(&hold);
    return 0;
}

struct Named {
    const char* name;
    int (*run)();
};

const Named kCases[] = {
    {"names", case_names},
    {"order", case_order},
    {"many", case_many},
    {"attempts", case_attempts},
    {"threads", case_threads},
    {"shared", case_shared},
    {"shared_new", case_shared_new},
    {"shared_threads", case_shared_threads},
    {"other_program", case_other_program},
    {"given_back", case_given_back},
    {"killed", case_killed},
    {"killed_making", case_killed_making},
    {"at_once", case_at_once},
    {"in_between", case_in_between},
    {"no_locks", case_no_locks},
    {"failures", case_failures},
    {"markers", case_markers},
    {"links", case_links},
    {"moved", case_moved},
    {"taken_back", case_taken_back},
    {"texts", case_texts},
    {"arguments", case_arguments},
};

const Named kParts[] = {
    {"hold", part_hold},
    {"hold-when-told", part_hold_when_told},
    {"two-when-told", part_two_when_told},
    {"hold-without-locks", part_hold_without_locks},
    {"stop", part_stop},
    {"at-once", part_at_once},
};

int
run(int argc, char** argv) {
    if (argc == 5 && std::strcmp(argv[1], "--second") == 0) {
        host_in(argv[3]);
        g_word = argv[4];
        for (const Named& part : kParts) {
            if (std::strcmp(argv[2], part.name) == 0) {
                return part.run();
            }
        }
        return 99;
    }
    for (const Named& test : kCases) {
        if (argc == 2 && std::strcmp(argv[1], test.name) == 0) {
            host_make();
            const int rc = host_has_locks() ? test.run() : host_not_checked("locks: this file system has none");
            host_remove(host_dir());
            return rc;
        }
    }
    DSD_FPRINTF(stderr, "usage: %s <case>\n", argv[0]);
    return 2;
}

} // namespace

int
main(int argc, char** argv) {
    return run(argc, argv);
}
