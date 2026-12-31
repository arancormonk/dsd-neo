// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_LIBRARY_START_*: which lists a program works on (dsd-neo/app_control/library_start.h), alone and
 * beside another one that starts, makes a library, works on old lists or is stopped anywhere in between.
 *
 * "The old list" is one file of saved systems beside the config folder. The maker of these tests makes the first
 * library of it, once: a second maker finds the file "maker" and ends the test. */

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/log.h>
#include <exception>
#include <functional>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "library_checks.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_start_steps.h"
#include "library_whole.h"
#include "second_process.h"
#include "stored_record_checks.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#endif

#ifdef _WIN32
#define SEPARATOR "\\"
#else
#define SEPARATOR "/"
#endif

namespace library_checks {

namespace {

using dsd_library::Obstacle;
using dsd_library::Started;
using dsd_library::StartRequest;
using dsd_library::StartStep;

const char* const kNew = "library.sessions" SEPARATOR "new";
const char* const kBefore = "library.sessions" SEPARATOR "before";
const char* const kOldList = R"([{"name":"one","uid":"0a0b0c0d-0000-4000-8000-000000000001"}])";

/* With a letter that has more than one byte. */
const char* const kNewFolder = "new \xC3\xBC";

std::string
deeper_folder() {
    return in_temporary(kNewFolder) + SEPARATOR "deeper";
}

std::string
old_list() {
    return in_temporary("old.json");
}

void
remove_tree(const std::string& path) {
    CHECK(!is_there(path) || dsd_remove_tree(path.c_str()) == 0);
}

void
remove_file(const std::string& path) {
    CHECK(!is_there(path) || dsd_remove_file(path.c_str()) == 0);
}

void
move_in_config(const char* from, const char* to) {
    CHECK(dsd_move_to_free(at(from).c_str(), at(to).c_str(), DSD_PATH_TYPE_DIR) == 0);
}

/* A link to a folder, which is one on Windows. */
void
remove_link(const std::string& path) {
    CHECK(dsd_remove_file(path.c_str()) == 0 || dsd_rmdir(path.c_str()) == 0);
}

/* As before the first start: an old list and no library. */
void
begin_anew() {
    dsd_library::start_forget_for_test();
    for (const char* const folder : {static_cast<const char*>("library"), kNew, kBefore}) {
        remove_tree(at(folder));
    }
    remove_file(at("library.made"));
    remove_file(in_temporary("maker"));
    put_text(old_list(), kOldList);
}

/* A library without records. */
void
put_library() {
    CHECK(dsd_mkdir(at("library").c_str(), 0700) == 0);
    make_library();
}

void
put_sessions() {
    const std::string dir = at("library.sessions");
    CHECK(is_there(dir) || dsd_mkdir(dir.c_str(), 0700) == 0);
}

/* The library before a replacement that was not finished. */
void
put_before() {
    put_sessions();
    put_library();
    put_text(store_file(Store::Systems), R"([{"name":"before","uid":"0a0b0c0d-0000-4000-8000-000000000009"}])");
    move_in_config("library", kBefore);
}

/* ---- What the caller brings along ---- */

int g_asked;
int g_makers;

Obstacle
may() {
    g_asked++;
    return Obstacle();
}

/* The first library, with the systems of the old list. */
Obstacle
bring_old_list() {
    g_makers++;
    std::FILE* const only = dsd_fopen_private(in_temporary("maker").c_str(), "wbx");
    CHECK(only != nullptr && std::fclose(only) == 0);
    const std::string text = text_at(old_list());
    dsd_library::Change::Write systems;
    systems.rows = dsd_library::split_rows(Store::Systems, text.data(), text.size(), "").rows;
    Obstacle failed = dsd_library::build_new(library_folder_config(), {systems});
    if (failed.reason != DSD_APP_LISTS_NO_REASON) {
        remove_file(in_temporary("maker"));
        return failed;
    }
    Obstacle not_put = dsd_library::put_new(library_folder_config());
    if (not_put.reason != DSD_APP_LISTS_NO_REASON) {
        remove_tree(at(kNew));
        remove_file(in_temporary("maker"));
    }
    return not_put;
}

/* A step that throws what is no std::exception. */
Obstacle
throw_a_number() {
    std::rethrow_exception(std::make_exception_ptr(7));
}

StartRequest
request() {
    StartRequest out;
    out.config_dir = library_folder_config();
    out.program = "terminal program";
    out.may_make = may;
    out.make = bring_old_list;
    return out;
}

Started
start_now() {
    return dsd_library::start(request(), nullptr);
}

/* ---- What is looked at ---- */

/* Whether `library.takeover.lock` can be had now. */
bool
takeover_is_free(bool shared) {
    dsd_file_lock* lock = nullptr;
    const dsd_file_lock_status status =
        dsd_file_lock_take(at("library.takeover.lock").c_str(), shared ? 1 : 0, 0, &lock);
    dsd_file_lock_release(lock);
    CHECK(status == DSD_FILE_LOCK_OK || status == DSD_FILE_LOCK_BUSY);
    return status == DSD_FILE_LOCK_OK;
}

/* The names of the systems of the library, in their order. */
std::vector<std::string>
names_in(const std::string& dir) {
    const dsd_library::Loaded now = dsd_library::read_folder(dir);
    CHECK(now.status == Status::Ok && now.at(Store::Systems).stored.state == State::Whole);
    std::vector<std::string> out;
    const std::vector<Row>& rows = now.at(Store::Systems).stored.rows;
    std::transform(rows.begin(), rows.end(), std::back_inserter(out), [](const Row& row) {
        const std::string text = stored_record_checks::text_of(row.fields.at(u"name"));
        return text.substr(1, text.size() - 2);
    });
    return out;
}

using Names = std::vector<std::string>;

/* On old lists because of @p why: nothing was made. With @p held no library can appear while this runs. */
void
check_old(const Started& started, dsd_app_lists_reason why, const std::string& name, bool held) {
    CHECK(started.source == DSD_APP_LISTS_OLD && dsd_library::source() == DSD_APP_LISTS_OLD);
    CHECK(started.obstacle.reason == why && started.obstacle.name == name);
    CHECK(started.made == DSD_APP_LISTS_NOT_MADE && started.loaded == Status::NotShared);
    CHECK(!is_there(at("library")) && !is_there(at(kNew)) && !is_there(at("library.made")));
    if (held) {
        CHECK(takeover_is_free(true) && !takeover_is_free(false));
    }
}

void
check_library(const Started& started, dsd_app_lists_made made, const Names& names) {
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && dsd_library::source() == DSD_APP_LISTS_LIBRARY);
    CHECK(started.obstacle.reason == DSD_APP_LISTS_NO_REASON && started.obstacle.name.empty());
    CHECK(started.made == made && dsd_managed_is_shared() != 0);
    CHECK(names_in(at("library")) == names);
    CHECK(is_there(at("library.made")) && !is_there(at(kNew)) && !is_there(at(kBefore)));
    CHECK(takeover_is_free(false));
}

/* ---- The other program ---- */

std::string g_name;
int g_wait_at = -1;
int g_steps_left = -1;

/* "a,w3": a program with the name "a" that waits at the first step 3 until it is told to go on. */
void
wait_at_step(StartStep step) {
    if (static_cast<int>(step) == g_wait_at) {
        g_wait_at = -1;
        CHECK(dsd_test_mark_set(library_folder_marks(), (g_name + "-waits").c_str()) == 0);
        CHECK(dsd_test_mark_await(library_folder_marks(), (g_name + "-goes-on").c_str()) == 0);
    }
}

/* "a,x7": one that is stopped for good before its step 7, those of the files it writes included. */
void
end_at_step() {
    if (g_steps_left-- == 0) {
        std::_Exit(kStopped);
    }
}

/* What the user of a program does then: one more system, in the lists that it works on. */
void
save_one(const Started& started, Library* library) {
    const std::string uid = g_name == "a" ? kSecond : "0a0b0c0d-0000-4000-8000-000000000003";
    if (started.source == DSD_APP_LISTS_LIBRARY) {
        CHECK(library->add(Store::Systems, record(library->mark(), uid, "{\"name\":\"" + g_name + "\"}")).status
              == Status::Ok);
    } else if (started.source == DSD_APP_LISTS_OLD) {
        std::string text = text_at(old_list());
        text.insert(text.size() - 1, ",{\"name\":\"" + g_name + "\",\"uid\":\"" + uid + "\"}");
        put_text(old_list(), text);
    }
}

/* A program that starts, says what came of it in the file "<name>-lists", and runs on until "<name>-ends". Its name
   comes first in @p word, then what is special about it, each after a comma. */
int
start_and_run(const std::string& word) {
    const std::string marks = library_folder_marks();
    StartRequest asked = request();
    asked.program = "desktop window";
    bool saves = false;
    bool gun = false;
    g_name = word.substr(0, word.find(','));
    for (std::size_t i = word.find(','); i != std::string::npos; i = word.find(',', i + 1)) {
        const char what = word[i + 1];
        const int number = what == 'w' || what == 'x' ? std::stoi(word.substr(i + 2)) : 0;
        saves = saves || what == 's';
        gun = gun || what == 'g';
        g_wait_at = what == 'w' ? number : g_wait_at;
        g_steps_left = what == 'x' ? number : g_steps_left;
        if (what == 'q') { /* who holds a lock now does not give it back */
            library_folder_limit_waits(300);
        } else if (what == 'd') {
            asked.config_dir = deeper_folder();
            asked.make = nullptr;
        } else if (what == 'n') {
            asked.may_make = []() { return Obstacle{DSD_APP_LISTS_WINDOW_STORES, "saved_systems.json"}; };
        }
    }
    if (g_steps_left >= 0) {
        dsd_library::start_hook_for_test([](StartStep /*step*/) { end_at_step(); });
        dsd_library::step_hook_for_test([](FileStep /*step*/, const char* /*path*/) {
            end_at_step();
            return StepFate::Go;
        });
    } else {
        dsd_library::start_hook_for_test(wait_at_step);
    }
    if (gun) {
        CHECK(dsd_test_mark_set(marks.c_str(), (g_name + "-ready").c_str()) == 0);
        CHECK(dsd_test_mark_await(marks.c_str(), "gun") == 0);
    }
    Library library(kPatientMs);
    const Started started = dsd_library::start(asked, &library);
    dsd_library::step_hook_for_test(nullptr);
    CHECK(started.source != DSD_APP_LISTS_LIBRARY || started.loaded == Status::Ok);
    if (saves) {
        library_folder_limit_waits(0);
        save_one(started, &library);
    }
    put_text(in_temporary(g_name + "-lists"), std::to_string(static_cast<int>(started.source)));
    CHECK(dsd_test_mark_set(marks.c_str(), (g_name + "-runs").c_str()) == 0);
    CHECK(dsd_test_mark_await(marks.c_str(), (g_name + "-ends").c_str()) == 0);
    return 0;
}

class Program {
  public:
    explicit Program(const std::string& word) : m_name(word.substr(0, word.find(','))) {
        for (const char* const mark : {"-waits", "-goes-on", "-ready", "-runs", "-ends", "-lists"}) {
            remove_file(in_temporary(m_name + mark));
        }
        m_process = start_part("start", word);
    }

    void
    await(const char* mark) const {
        CHECK(dsd_test_mark_await(library_folder_marks(), (m_name + mark).c_str()) == 0);
    }

    void
    go_on() const {
        CHECK(dsd_test_mark_set(library_folder_marks(), (m_name + "-goes-on").c_str()) == 0);
    }

    /* Which lists it works on, once it does. */
    dsd_app_lists
    lists() const {
        await("-runs");
        return static_cast<dsd_app_lists>(std::stoi(text_at(in_temporary(m_name + "-lists"))));
    }

    void
    end() const {
        CHECK(dsd_test_mark_set(library_folder_marks(), (m_name + "-ends").c_str()) == 0);
        CHECK(dsd_test_process_wait(m_process) == 0);
    }

  private:
    std::string m_name;
    dsd_test_process* m_process;
};

} // namespace

/* ---- One program ---- */

int
start_first() {
    begin_anew();
    CHECK(dsd_library::source() == DSD_APP_LISTS_OLD);
    Library library(kPatientMs);
    Started started = dsd_library::start(request(), &library);
    check_library(started, DSD_APP_LISTS_MADE, {"one"});
    CHECK(started.loaded == Status::Ok && library.rows(Store::Systems).size() == 1);
    CHECK(g_asked == 1 && g_makers == 1);
    CHECK(text_at(old_list()) == kOldList);
    check_library(dsd_library::start(request(), nullptr), DSD_APP_LISTS_MADE, {"one"}); /* what was decided stays */
    CHECK(g_makers == 1);
    const std::string mark = library.mark();
    /* The next start finds it, and leaves word again where that is gone. */
    remove_file(at("library.made"));
    dsd_library::start_forget_for_test();
    started = start_now();
    check_library(started, DSD_APP_LISTS_NOT_MADE, {"one"});
    CHECK(g_asked == 1 && g_makers == 1 && text_at(at("library" SEPARATOR "mark")) == mark);
    /* Another library has another mark. */
    begin_anew();
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    CHECK(text_at(at("library" SEPARATOR "mark")) != mark);
#if !DSD_PLATFORM_WIN_NATIVE
    struct stat st = {};
    CHECK(::stat(at("library").c_str(), &st) == 0);
    CHECK(library_folder_keeps_modes() == 0 || (st.st_mode & 0777) == 0700);
#endif
    return 0;
}

int
start_config_folder() {
    StartRequest asked = request();
    asked.make = nullptr;
    asked.config_dir = "";
    Started started = dsd_library::start(asked, nullptr);
    CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_NO_RIGHT);
    dsd_library::start_forget_for_test();
    /* A file is in its place. */
    asked.config_dir = in_temporary("file");
    put_text(asked.config_dir, "");
    started = dsd_library::start(asked, nullptr);
    CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_NO_RIGHT);
    CHECK(started.obstacle.name == asked.config_dir);
    dsd_library::start_forget_for_test();
    remove_file(asked.config_dir);
#if !DSD_PLATFORM_WIN_NATIVE
    /* One that is there keeps its rights. */
    struct stat st = {};
    asked.config_dir = in_temporary("wide");
    CHECK(::mkdir(asked.config_dir.c_str(), 0700) == 0 && ::chmod(asked.config_dir.c_str(), 0755) == 0);
    asked.may_make = []() { return Obstacle{DSD_APP_LISTS_RESTORE_WAITS, ""}; };
    CHECK(dsd_library::start(asked, nullptr).obstacle.reason == DSD_APP_LISTS_RESTORE_WAITS);
    CHECK(::stat(asked.config_dir.c_str(), &st) == 0);
    CHECK(library_folder_keeps_modes() == 0 || (st.st_mode & 0777) == 0755);
    dsd_library::start_forget_for_test();
    remove_tree(asked.config_dir);
#endif
    /* It is made with those above it: by another program, which gives it back when it ends. */
    const Program other("a,d");
    CHECK(other.lists() == DSD_APP_LISTS_LIBRARY);
    CHECK(is_there(deeper_folder() + "/library/mark") && is_there(deeper_folder() + "/library.made"));
    other.end();
#if !DSD_PLATFORM_WIN_NATIVE
    CHECK(::stat(deeper_folder().c_str(), &st) == 0);
    CHECK(library_folder_keeps_modes() == 0 || (st.st_mode & 0777) == 0700);
#endif
    remove_tree(in_temporary(kNewFolder));
    return 0;
}

/* Every reason of the caller's: old lists, and nobody can make a library while this runs. */
int
start_reasons() {
    StartRequest asked = request();
    for (int reason = DSD_APP_LISTS_WINDOW_STORES; reason <= DSD_APP_LISTS_TOO_LARGE; reason++) {
        begin_anew();
        asked.may_make = [reason]() { return Obstacle{static_cast<dsd_app_lists_reason>(reason), "a name"}; };
        check_old(dsd_library::start(asked, nullptr), static_cast<dsd_app_lists_reason>(reason), "a name", true);
    }
    begin_anew();
    asked.may_make = nullptr;
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NO_REASON, "", true);
    begin_anew();
    asked.may_make = []() -> Obstacle { throw std::runtime_error("a test"); };
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NO_RIGHT, library_folder_config(), true);
    begin_anew();
    asked.may_make = throw_a_number;
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NO_RIGHT, library_folder_config(), true);
    CHECK(g_makers == 0 && dsd_managed_is_shared() == 0 && !is_there(at("library.lock")));
    return 0;
}

int
start_maker_fails() {
    StartRequest asked = request();
    begin_anew();
    asked.make = []() { return Obstacle{DSD_APP_LISTS_UNREADABLE, "scan_lists.json"}; };
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_UNREADABLE, "scan_lists.json", true);
    begin_anew();
    asked.make = []() -> Obstacle { throw std::runtime_error("a test"); };
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NO_RIGHT, library_folder_config(), true);
    begin_anew();
    asked.make = throw_a_number;
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NO_RIGHT, library_folder_config(), true);
    begin_anew();
    asked.make = []() { return Obstacle(); }; /* and there is none */
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_UNREADABLE,
              library_folder_config() + std::string("/library"), true);
    CHECK(dsd_managed_is_shared() == 0);
    /* A store that was written and is not there when it is read back: settings read the same without one. */
    begin_anew();
    asked.make = []() {
        dsd_library::Change::Write settings;
        settings.store = Store::Settings;
        settings.rows.push_back(record("", "", "{\"tuner/gainDb\":20}"));
        const Steps steps([](FileStep step, int /*number*/) {
            if (step == FileStep::Stage && is_there(at(kNew) + SEPARATOR "settings.json")) {
                remove_file(at(kNew) + SEPARATOR "settings.json");
            }
            return StepFate::Go;
        });
        return dsd_library::build_new(library_folder_config(), {settings});
    };
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_UNREADABLE,
              library_folder_config() + std::string("/library.sessions/new/settings.json"), true);
    /* More than a store may have. */
    begin_anew();
    asked.make = []() {
        dsd_library::Change::Write lists;
        lists.store = Store::ScanLists;
        const std::string name = "\"" + std::string(17U << 20, 'x') + "\"";
        lists.rows.emplace_back();
        lists.rows.back().fields[u"name"] = dsd_library::Json(name.begin(), name.end());
        return dsd_library::build_new(library_folder_config(), {lists});
    };
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_TOO_LARGE, "scan_lists.json", true);
    begin_anew();
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    return 0;
}

int
start_no_locks() {
    const std::string config = library_folder_config();
    for (const int how : {1, 3, 4}) {
        begin_anew();
        put_before();
        library_folder_break_locks(how);
        const dsd_app_lists_reason why = how == 4 ? DSD_APP_LISTS_NO_ROOM : DSD_APP_LISTS_NO_RIGHT;
        check_old(start_now(), why, how == 4 ? "" : config, false);
        CHECK(is_there(at(kBefore) + SEPARATOR "mark"));
        remove_tree(at(kBefore));
        dsd_library::start_forget_for_test();
        check_old(start_now(), why, how == 4 ? "" : config, false);
        library_folder_break_locks(0);
    }
    CHECK(g_asked == 0 && dsd_managed_is_shared() == 0);
    begin_anew();
    remove_file(at("library.takeover.lock"));
    remove_tree(at("library.sessions"));
    if (library_folder_read_only(config.c_str(), 1) != 0) {
        const Started started = start_now();
        (void)library_folder_read_only(config.c_str(), 0);
        check_old(started, DSD_APP_LISTS_NO_RIGHT, config, false);
        CHECK(!is_there(at("library.takeover.lock")));
        /* The lock is there from before, and can be had. */
        begin_anew();
        put_text(at("library.takeover.lock"), "");
        CHECK(library_folder_read_only(config.c_str(), 1) != 0);
        const Started locked = start_now();
        (void)library_folder_read_only(config.c_str(), 0);
        check_old(locked, DSD_APP_LISTS_NO_RIGHT, at("library.sessions"), true);
        CHECK(!is_there(at("library.sessions")));
    }
    return 0;
}

/* The disk is full at each step of making it: old lists and nothing left behind, or a library that is whole. */
int
start_disk_full() {
    int number = 0;
    int count = 0;
    int refused = 0;
    do {
        begin_anew();
        Started started;
        {
            const Steps steps([number](FileStep step, int now) {
                errno = ENOSPC;
                return now != number             ? StepFate::Go
                       : step == FileStep::Close ? StepFate::DoneButFails /* a stream is gone either way */
                                                 : StepFate::Fail;
            });
            started = start_now();
            count = Steps::count();
        }
        if (started.source == DSD_APP_LISTS_LIBRARY && !is_there(at("library.made"))) {
            /* Its mark could not be read just then: the next start leaves the word. */
            CHECK(started.made == DSD_APP_LISTS_MADE);
            dsd_library::start_forget_for_test();
            check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {"one"});
        } else if (started.source == DSD_APP_LISTS_LIBRARY) {
            check_library(started, DSD_APP_LISTS_MADE, {"one"});
        } else {
            check_old(started, started.obstacle.reason, started.obstacle.name, true);
            CHECK(started.obstacle.reason == DSD_APP_LISTS_NO_ROOM
                  || started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
            refused++;
            dsd_library::start_forget_for_test();
            check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
        }
        number++;
    } while (number <= count);
    CHECK(refused >= 9); /* two files of four steps each, and the folder's rename */
    return 0;
}

/* Memory runs out anywhere: what is answered is what source() says and what the next start finds, and the lock is held
   exactly with old lists. */
int
start_memory() {
    if (!can_be_short_of_memory()) {
        return library_folder_not_checked("too little memory: operator new cannot be replaced here");
    }
    const std::string name(300, 'x');
    StartRequest asked = request();
    asked.may_make = [&name]() { return Obstacle{DSD_APP_LISTS_UNREADABLE, name}; };
    long nth = 0;
    int without = 0;
    bool failed = true;
    begin_anew();
    while (failed) {
        dsd_library::start_forget_for_test();
        Started started;
        failed = short_of_memory(nth++, [&]() { started = dsd_library::start(asked, nullptr); });
        const bool old = started.source == DSD_APP_LISTS_OLD;
        without += old ? 0 : 1;
        CHECK((old || started.source == DSD_APP_LISTS_NONE) && dsd_library::source() == started.source);
        CHECK(takeover_is_free(false) == !old);
        const Started again = dsd_library::start(asked, nullptr);
        CHECK(again.source == DSD_APP_LISTS_OLD && again.obstacle.reason != DSD_APP_LISTS_NO_REASON);
        CHECK(dsd_library::source() == DSD_APP_LISTS_OLD && !takeover_is_free(false));
    }
    CHECK(without > 5);
    return 0;
}

/* ---- What is not the programs' own ---- */

/* `library.sessions` itself: a link to a folder with the same names in it, or a file. */
static void
check_sessions_not_ours() {
    const std::string sessions = at("library.sessions");
    const std::string elsewhere = in_temporary("theirs");
    const auto is_as_it_was = [&elsewhere]() {
        return text_at(elsewhere + SEPARATOR "old-1" SEPARATOR "letter.txt") == "mine"
               && text_at(elsewhere + SEPARATOR "new" SEPARATOR "letter.txt") == "mine"
               && text_at(elsewhere + SEPARATOR "before" SEPARATOR "mark") == kMark;
    };
    begin_anew();
    put_before();
    CHECK(dsd_move_to_free(sessions.c_str(), elsewhere.c_str(), DSD_PATH_TYPE_DIR) == 0);
    for (const char* const name : {"old-1", "new"}) {
        CHECK(dsd_mkdir((elsewhere + SEPARATOR + name).c_str(), 0700) == 0);
        put_text(elsewhere + SEPARATOR + name + SEPARATOR "letter.txt", "mine");
    }
    if (library_folder_link(elsewhere.c_str(), sessions.c_str()) != 0) {
        const Started started = start_now();
        CHECK(dsd_library::make_empty(library_folder_config()).reason == DSD_APP_LISTS_NO_RIGHT);
        put_library();
        dsd_library::start_forget_for_test();
        const dsd_app_lists lists = start_now().source;
        const bool same = is_as_it_was();
        remove_link(sessions);
        CHECK(same && lists == DSD_APP_LISTS_LIBRARY);
        CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_NO_RIGHT);
        CHECK(started.obstacle.name == library_folder_config() + std::string("/library.sessions"));
    }
    remove_tree(elsewhere);
    begin_anew();
    put_text(sessions, "mine");
    check_old(start_now(), DSD_APP_LISTS_NO_RIGHT, library_folder_config() + std::string("/library.sessions"), true);
    CHECK(text_at(sessions) == "mine");
    remove_file(sessions);
}

/* Links, files and folders of the user's where the programs keep theirs: nothing of them is made, removed or taken for
   a library. */
int
start_not_ours() {
    const std::string config = library_folder_config();
    CHECK(run_part("sessions-not-ours", "") == 0); /* before this program has a slot there */
    /* In the config folder these names mean nothing. */
    begin_anew();
    for (const char* const mine : {"library.new", "library.before"}) {
        CHECK(dsd_mkdir(at(mine).c_str(), 0700) == 0);
        put_text(at(mine) + SEPARATOR "letter.txt", "mine");
    }
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    for (const char* const mine : {"library.new", "library.before"}) {
        CHECK(text_at(at(mine) + SEPARATOR "letter.txt") == "mine");
        remove_tree(at(mine));
    }
    /* What has the name of the library and no mark is left to the user, without a word that there was one. */
    begin_anew();
    put_text(at("library"), "mine");
    Started started = start_now();
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && started.loaded == Status::CannotRead);
    CHECK(text_at(at("library")) == "mine" && !is_there(at("library.made")));
    remove_file(at("library"));
    begin_anew();
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    /* One to be brought back that is no library. */
    begin_anew();
    g_asked = 0;
    g_makers = 0;
    CHECK(dsd_mkdir(at(kBefore).c_str(), 0700) == 0);
    put_text(at(kBefore) + SEPARATOR "letter.txt", "mine");
    check_old(start_now(), DSD_APP_LISTS_UNREADABLE, config + "/library.sessions/before", true);
    CHECK(text_at(at(kBefore) + SEPARATOR "letter.txt") == "mine");
    /* Something else that has the name of the note. */
    begin_anew();
    CHECK(dsd_mkdir(at("library.made").c_str(), 0700) == 0);
    started = start_now();
    remove_tree(at("library.made"));
    check_old(started, DSD_APP_LISTS_NO_RIGHT, config + "/library.made", true);
    if (library_folder_link(in_temporary("nowhere").c_str(), at("library.made").c_str()) != 0) {
        dsd_library::start_forget_for_test();
        started = start_now();
        remove_link(at("library.made"));
        check_old(started, DSD_APP_LISTS_NO_RIGHT, config + "/library.made", true);
    }
    CHECK(g_asked == 0 && g_makers == 0);
    return 0;
}

/* ---- What cannot be found out ---- */

int
start_not_known() {
    const auto no_lists = [](const std::string& name) {
        const Started started = start_now();
        CHECK(started.source == DSD_APP_LISTS_NONE && dsd_library::source() == DSD_APP_LISTS_NONE);
        CHECK(started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
        CHECK(started.obstacle.name == library_folder_config() + name && started.made == DSD_APP_LISTS_NOT_MADE);
        library_folder_fail_look("", 0);
        library_folder_fail_read(0);
        library_folder_break_locks(0);
        CHECK(takeover_is_free(false) && dsd_managed_is_shared() == 0 && g_makers == 0 && g_asked == 0);
    };
    begin_anew();
    put_before();
    /* Whether there is a library, also only once this program is alone or has both locks. */
    for (const int looks : {0, 1, 2}) {
        library_folder_fail_look("/library", looks);
        no_lists("/library");
    }
    library_folder_fail_look("/library.sessions/before", 0);
    no_lists("/library.sessions/before");
    /* A mark that cannot be read now. */
    library_folder_fail_read(1);
    no_lists("/library.sessions/before");
    /* A lock that fails for no reason that lasts. */
    library_folder_break_locks(2);
    no_lists("");
    remove_tree(at(kBefore));
    library_folder_break_locks(2);
    no_lists("");
    library_folder_fail_look("/library.made", 0);
    no_lists("/library.made");
    /* A look that failed says no more when the lock then cannot be had for want of a right. */
    library_folder_fail_look("/library", 0);
    library_folder_break_locks(3);
    no_lists("/library");
    library_folder_fail_look("config", 0);
    library_folder_break_locks(3);
    no_lists("");
    /* The lock could be had a moment ago. */
    dsd_library::start_hook_for_test([](StartStep step) {
        if (step == StartStep::LetGo) {
            library_folder_break_locks(1);
        }
    });
    g_asked = -1; /* it comes to that question */
    no_lists("/library.takeover.lock");
    dsd_library::start_hook_for_test(nullptr);
    /* And then it can. */
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    return 0;
}

/* Looks that change between the turns of a start: it ends all the same. */
int
start_restless() {
    const auto ends = [](int (*answer)(int nth), dsd_app_lists_reason why) {
        library_folder_stop_clock(1);
        library_folder_answer_looks("/library.sessions/before", answer);
        const Started started = start_now();
        library_folder_answer_looks("", nullptr);
        library_folder_stop_clock(0);
        CHECK(started.source == DSD_APP_LISTS_NONE && started.obstacle.reason == why && takeover_is_free(false));
    };
    begin_anew();
    put_before();
    /* Seen without the lock, and with it each time not to be told. */
    ends(
        [](int nth) {
            CHECK(nth <= 2);
            return nth % 2 == 0 ? -1 : 1;
        },
        DSD_APP_LISTS_UNREADABLE);
    /* Seen without the lock, and with it each time gone. A look takes a second. */
    ends(
        [](int nth) {
            CHECK(nth <= 20);
            dsd_sleep_ns(std::uint64_t{1000000000});
            return nth % 2 == 0 ? 0 : 1;
        },
        DSD_APP_LISTS_OTHERS_RUN);
    check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {"before"});
    return 0;
}

/* What counts is where the folder is, not what a move says. */
int
start_moves() {
    const std::string config = library_folder_config();
    begin_anew();
    library_folder_lie_about_moves(1);
    check_old(start_now(), DSD_APP_LISTS_NO_RIGHT, config + "/library.sessions/new", true);
    begin_anew();
    put_before();
    check_old(start_now(), DSD_APP_LISTS_NO_RIGHT, config + "/library.sessions/before", true);
    CHECK(is_there(at(kBefore)));
    library_folder_lie_about_moves(0);
    dsd_library::start_forget_for_test();
    const auto fails_but_is_done = [](FileStep step, int /*number*/) {
        errno = EIO;
        return step == FileStep::Replace ? StepFate::DoneButFails : StepFate::Go;
    };
    {
        const Steps steps(fails_but_is_done);
        check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {"before"});
        begin_anew();
        check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    }
    /* It arrived, but nobody can tell so: the next look finds it. */
    begin_anew();
    put_before();
    library_folder_fail_look("/library.sessions/before", 2);
    const Started started = start_now();
    library_folder_fail_look("", 0);
    check_library(started, DSD_APP_LISTS_NOT_MADE, {"before"});
    return 0;
}

/* The library is there, and the lock between the programs is not to be had: the log says why nothing was read. The word
   that there is a library is left all the same, also where sharing fails for good. */
int
start_busy() {
    static std::string said;
    dsd_neo_log_set_tap([](dsd_neo_log_level_t, const char* text, void*) { said += text; }, nullptr);
    const Peer peer;
    begin_anew();
    put_library();
    /* By a program that has not shared yet. */
    remove_file(at("library.lock"));
    CHECK(dsd_mkdir(at("library.lock").c_str(), 0700) == 0); /* the lock fails, and for good */
    const Program other("a");
    CHECK(other.lists() == DSD_APP_LISTS_LIBRARY && is_there(at("library.made")));
    other.end();
    CHECK(dsd_rmdir(at("library.lock").c_str()) == 0);
    remove_file(at("library.made"));
    peer.hold_lock();
    Library library(100);
    Started started = dsd_library::start(request(), &library);
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && started.loaded == Status::Busy);
    CHECK(said.find("it was not read yet") != std::string::npos && is_there(at("library.made")));
    peer.let_go();
    return 0;
}

/* ---- After there was a library ---- */

int
start_deleted() {
    begin_anew();
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    dsd_library::start_forget_for_test();
    remove_tree(at("library"));
    Library library(kPatientMs);
    const Started started = dsd_library::start(request(), &library);
    check_library(started, DSD_APP_LISTS_EMPTIED, {});
    CHECK(started.loaded == Status::Ok && library.rows(Store::Systems).empty());
    CHECK(g_makers == 1 && text_at(old_list()) == kOldList);
    /* Who may not make the first one makes an empty one. */
    dsd_library::start_forget_for_test();
    remove_tree(at("library"));
    StartRequest asked = request();
    asked.may_make = []() { return Obstacle{DSD_APP_LISTS_WINDOW_STORES, "saved_systems.json"}; };
    check_library(dsd_library::start(asked, nullptr), DSD_APP_LISTS_EMPTIED, {});
    /* Without the word nobody knows of it. */
    dsd_library::start_forget_for_test();
    remove_tree(at("library"));
    remove_file(at("library.made"));
    remove_file(in_temporary("maker"));
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    return 0;
}

int
start_brought_back() {
    const Peer peer;
    begin_anew();
    put_before();
    /* It cannot be renamed: old lists, and it stays for the next start. */
    {
        const Steps steps([](FileStep step, int /*number*/) {
            errno = EIO;
            return step == FileStep::Replace ? StepFate::Fail : StepFate::Go;
        });
        const Started started = start_now();
        check_old(started, DSD_APP_LISTS_NO_RIGHT, library_folder_config() + std::string("/library.sessions/before"),
                  true);
    }
    CHECK(g_makers == 0 && g_asked == 0 && dsd_managed_is_shared() == 0);
    /* A save of the other program is under way and does not end: neither the library nor anything else. */
    dsd_library::start_forget_for_test();
    peer.hold_lock();
    library_folder_limit_waits(200);
    library_folder_forget_waits();
    CHECK(start_now().source == DSD_APP_LISTS_NONE && dsd_library::source() == DSD_APP_LISTS_NONE);
    CHECK(library_folder_one_end() != 0); /* the second wait gets what the first one left */
    library_folder_limit_waits(0);
    CHECK(is_there(at(kBefore)) && !is_there(at("library")) && takeover_is_free(false));
    peer.let_go();
    check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {"before"});
    CHECK(text_at(at("library" SEPARATOR "mark")) == kMark && g_makers == 0);
    /* Beside a library it may be all there is if that cannot be read whole. */
    begin_anew();
    put_before();
    put_library();
    put_text(store_file(Store::Profiles), "[");
    CHECK(start_now().source == DSD_APP_LISTS_LIBRARY && names_in(at(kBefore)) == Names({"before"}));
    /* Else the replacement was finished: it goes, and does not come back when the library is removed by hand. */
    remove_file(store_file(Store::Profiles));
    dsd_library::start_forget_for_test();
    check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {});
    CHECK(!is_there(at("library.sessions" SEPARATOR "old-1")));
    remove_tree(at("library"));
    dsd_library::start_forget_for_test();
    check_library(start_now(), DSD_APP_LISTS_EMPTIED, {});
    /* The library goes to be replaced right after it was seen, and that is not finished. */
    begin_anew();
    put_library();
    put_text(store_file(Store::Systems), kOldList);
    put_sessions();
    dsd_library::start_hook_for_test([](StartStep step) {
        if (step == StartStep::Looked) {
            dsd_library::start_hook_for_test(nullptr);
            move_in_config("library", kBefore);
        }
    });
    Library library(kPatientMs);
    const Started went = dsd_library::start(request(), &library);
    check_library(went, DSD_APP_LISTS_NOT_MADE, {"one"});
    CHECK(went.loaded == Status::Ok && library.rows(Store::Systems).size() == 1);
    /* Another program was faster, right before this one has the lock. */
    begin_anew();
    put_before();
    library_folder_before_lock([]() { move_in_config(kBefore, "library"); });
    check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {"before"});
    return 0;
}

int
start_replaced_removed() {
    begin_anew();
    put_library();
    const std::vector<std::string> gone = {"old-1", "old-27"};
    const std::vector<std::string> stays = {"old-", "old-x", "old-1x", "older-1", "07", "new"};
    const auto put_all = [&]() {
        for (const std::vector<std::string>& names : {gone, stays}) {
            for (const std::string& name : names) {
                const std::string dir = at("library.sessions" SEPARATOR + name);
                CHECK(is_there(dir) || dsd_mkdir(dir.c_str(), 0700) == 0);
                put_text(dir + SEPARATOR "mark", kOtherMark);
            }
        }
    };
    const auto are_there = [](const std::vector<std::string>& names) {
        return std::count_if(names.begin(), names.end(),
                             [](const std::string& name) { return is_there(at("library.sessions" SEPARATOR + name)); });
    };
    put_sessions();
    put_all();
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_file_lock_take(at("library.takeover.lock").c_str(), 1, 0, &lock) == DSD_FILE_LOCK_OK);
    CHECK(start_now().source == DSD_APP_LISTS_LIBRARY);
    CHECK(are_there(gone) == 2 && are_there(stays) == 6); /* somebody may be at it */
    dsd_file_lock_release(lock);
    dsd_library::start_forget_for_test();
    CHECK(start_now().source == DSD_APP_LISTS_LIBRARY);
    CHECK(are_there(gone) == 0 && are_there(stays) == 6);
    /* And by who brings one back. */
    begin_anew();
    put_before();
    put_all();
    CHECK(start_now().source == DSD_APP_LISTS_LIBRARY && names_in(at("library")) == Names({"before"}));
    CHECK(are_there(gone) == 0 && are_there(stays) == 6);
    for (const std::string& name : stays) {
        remove_tree(at("library.sessions" SEPARATOR + name));
    }
    return 0;
}

/* A library where this user may not write is the library, read-only. */
int
start_read_only() {
    begin_anew();
    put_library();
    put_text(store_file(Store::Systems), kOldList);
    library_folder_break_locks(library_folder_read_only(library_folder_config(), 1) != 0 ? 0 : 3);
    Library library(kPatientMs);
    const Started started = dsd_library::start(request(), &library);
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && started.loaded == Status::Ok);
    CHECK(library.rows(Store::Systems).size() == 1);
    CHECK(library.add(Store::Systems, record(library.mark(), kSecond, "{}")).status == Status::ReadOnly);
    CHECK(dsd_managed_current_mode() == DSD_MANAGED_NO_LOCKS);
    (void)library_folder_read_only(library_folder_config(), 0);
    library_folder_break_locks(0);
    return 0;
}

/* The reader of any folder: no lock, nothing written, nothing repaired. */
int
start_reader() {
    const std::string dir = in_temporary("anywhere");
    const std::string lists = R"([{"name":"no id"},{"name":"twice","uid":"a"},{"name":"twice","uid":"a"}])";
    const std::string broken = R"([{"name":"p","uid":"p"},7])";
    begin_anew();
    CHECK(dsd_library::read_folder(dir).status == Status::Absent);
    CHECK(dsd_mkdir(dir.c_str(), 0700) == 0);
    CHECK(dsd_library::read_folder(dir).status == Status::CannotRead);
    put_text(dir + SEPARATOR "mark", kMark);
    put_text(dir + SEPARATOR "scan_lists.json", lists);
    put_text(dir + SEPARATOR "decryption_profiles.json", broken);
    const int waits = library_folder_waits();
    const dsd_library::Loaded now = dsd_library::read_folder(dir);
    CHECK(now.status == Status::Ok && now.mark == kMark && now.dir == dir && now.read_only);
    CHECK(now.at(Store::Systems).stored.state == State::Whole && now.at(Store::Systems).stored.rows.empty());
    CHECK(now.at(Store::Profiles).stored.state == State::Damaged && now.at(Store::Profiles).stored.rows.size() == 1);
    const std::vector<Row>& rows = now.at(Store::ScanLists).stored.rows;
    CHECK(rows.size() == 3 && rows[0].uid.empty() && rows[1].uid == u"a" && rows[2].uid == u"a");
    CHECK(library_folder_waits() == waits && !is_there(at("library.lock")));
    CHECK(text_at(dir + SEPARATOR "scan_lists.json") == lists);
    CHECK(text_at(dir + SEPARATOR "decryption_profiles.json") == broken);
    remove_tree(dir);
    return 0;
}

int
start_in_c() {
    struct Calls {
        int asked;
        int made;
        dsd_app_lists_reason reason;
        std::string name;
    } calls = {0, 0, DSD_APP_LISTS_UNREADABLE, std::string(DSD_APP_LISTS_NAME_MAX - 2, 'x') + "\xC3\xBC"};

    const std::string config = library_folder_config();
    dsd_app_library_request asked = {};
    asked.config_dir = config.c_str();
    asked.program = "terminal program";
    asked.user = &calls;
    asked.may_make = [](void* user, dsd_app_lists_obstacle* obstacle) {
        Calls* const seen = static_cast<Calls*>(user);
        seen->asked++;
        obstacle->reason = seen->reason;
        (void)DSD_SNPRINTF(obstacle->name, sizeof obstacle->name, "%s", seen->name.c_str());
    };
    asked.make = [](void* user, dsd_app_lists_obstacle* obstacle) {
        static_cast<Calls*>(user)->made++;
        obstacle->reason = bring_old_list().reason;
    };
    begin_anew();
    CHECK(dsd_app_library_source() == DSD_APP_LISTS_OLD);
    dsd_app_library_started started = dsd_app_library_start(&asked);
    CHECK(started.lists == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
    CHECK(started.obstacle.name == std::string(DSD_APP_LISTS_NAME_MAX - 2, 'x')); /* no half letter */
    CHECK(calls.asked == 1 && calls.made == 0 && started.readable == 0);
    calls.reason = DSD_APP_LISTS_NO_REASON;
    begin_anew();
    started = dsd_app_library_start(&asked);
    CHECK(started.lists == DSD_APP_LISTS_LIBRARY && dsd_app_library_source() == DSD_APP_LISTS_LIBRARY);
    CHECK(started.made == DSD_APP_LISTS_MADE && calls.made == 1 && started.readable == 1);
    CHECK(started.obstacle.name[0] == '\0');
    return 0;
}

/* ---- Two programs ---- */

/* Another program works on old lists, so none is made beside it. */
int
start_others_run() {
    begin_anew();
    const Program other("b,n");
    CHECK(other.lists() == DSD_APP_LISTS_OLD);
    const std::uint64_t before = dsd_time_monotonic_ns();
    check_old(start_now(), DSD_APP_LISTS_OTHERS_RUN, "", true);
    CHECK(dsd_time_monotonic_ns() - before >= std::uint64_t{2000000000});
    CHECK(g_asked == 1 && g_makers == 0 && dsd_managed_is_shared() == 0);
    /* Also where an old library could be brought back, which that program could not do. */
    dsd_library::start_forget_for_test();
    put_before();
    library_folder_limit_waits(200);
    check_old(start_now(), DSD_APP_LISTS_OTHERS_RUN, "", true);
    library_folder_limit_waits(0);
    remove_tree(at(kBefore));
    other.end();
    dsd_library::start_forget_for_test();
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    return 0;
}

/* Another program is making one and does not get done: no lists at all, and the start can be asked again. */
int
start_stuck() {
    begin_anew();
    const Program other("a,w" + std::to_string(static_cast<int>(StartStep::AloneLooked)));
    other.await("-waits");
    library_folder_limit_waits(200);
    library_folder_stop_clock(1);
    const Started started = start_now();
    library_folder_stop_clock(0);
    library_folder_limit_waits(0);
    CHECK(started.source == DSD_APP_LISTS_NONE && dsd_library::source() == DSD_APP_LISTS_NONE);
    CHECK(started.obstacle.reason == DSD_APP_LISTS_OTHERS_RUN && dsd_managed_is_shared() == 0);
    CHECK(library_folder_takeover_wait_ns() == std::uint64_t{15000000000});
    CHECK(g_makers == 0 && !is_there(at("library")));
    other.go_on();
    CHECK(other.lists() == DSD_APP_LISTS_LIBRARY);
    check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {"one"});
    other.end();
    return 0;
}

/* Another program that gets the lock alone when it is told to, and gives it back when it is told to. */
static int
hold_takeover() {
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_test_mark_await(library_folder_marks(), "take") == 0);
    CHECK(dsd_file_lock_take(at("library.takeover.lock").c_str(), 0, 0, &lock) == DSD_FILE_LOCK_OK);
    CHECK(dsd_test_mark_set(library_folder_marks(), "taken") == 0);
    CHECK(dsd_test_mark_await(library_folder_marks(), "drop") == 0);
    dsd_file_lock_release(lock);
    return 0;
}

static StartStep g_take_at;
static int g_takes_in;

/* What a start comes to, on a stopped clock, when another program is alone from the step @p at on, the @p nth time
   it is there, until this one waits for it and @p seconds have gone by. */
static Started
start_while_held(const StartRequest& asked, StartStep at, int nth, unsigned seconds) {
    static unsigned wait_s;
    for (const char* const mark : {"take", "taken", "drop"}) {
        remove_file(in_temporary(mark));
    }
    dsd_test_process* const other = start_part("hold-takeover", "");
    g_take_at = at;
    g_takes_in = nth;
    wait_s = seconds;
    dsd_library::start_hook_for_test([](StartStep step) {
        if (step == g_take_at && --g_takes_in == 0) {
            CHECK(dsd_test_mark_set(library_folder_marks(), "take") == 0);
            CHECK(dsd_test_mark_await(library_folder_marks(), "taken") == 0);
        }
    });
    library_folder_before_takeover_wait([]() {
        dsd_sleep_ns(std::uint64_t{1000000000} * wait_s);
        CHECK(dsd_test_mark_set(library_folder_marks(), "drop") == 0);
    });
    library_folder_stop_clock(1);
    const Started started = dsd_library::start(asked, nullptr);
    library_folder_stop_clock(0);
    dsd_library::start_hook_for_test(nullptr);
    CHECK(dsd_test_process_wait(other) == 0);
    return started;
}

/* The time for which another program is alone is none in which somebody works on old lists: when it ends without a
   library this one makes it. And who tried to make one, however long that took, waits as at the beginning. */
int
start_waits() {
    begin_anew();
    StartRequest asked = request();
    asked.make = []() {
        dsd_sleep_ns(std::uint64_t{20000000000});
        return Obstacle{DSD_APP_LISTS_UNREADABLE, "a name"};
    };
    check_old(start_while_held(asked, StartStep::Looked, 2, 1), DSD_APP_LISTS_UNREADABLE, "a name", true);
    CHECK(library_folder_takeover_wait_ns() == std::uint64_t{15000000000});
    begin_anew();
    check_library(start_while_held(request(), StartStep::LetGo, 1, 3), DSD_APP_LISTS_MADE, {"one"});
    return 0;
}

/* Two start at the same moment, again and again: one library, one maker, and both work on it, or both on old lists. */
int
start_both_at_once() {
    constexpr int kRounds = 200;
    int made = 0;
    for (int round = 0; round < kRounds; ++round) {
        begin_anew();
        remove_file(in_temporary("gun"));
        const bool replaced = round % 4 == 3;
        if (replaced) {
            put_before();
        }
        const Program a("a,g");
        const Program b("b,g");
        a.await("-ready");
        b.await("-ready");
        CHECK(dsd_test_mark_set(library_folder_marks(), "gun") == 0);
        const dsd_app_lists lists = a.lists();
        CHECK(lists == b.lists() && lists != DSD_APP_LISTS_NONE);
        CHECK(is_there(at("library")) == (lists == DSD_APP_LISTS_LIBRARY));
        if (lists == DSD_APP_LISTS_LIBRARY) {
            made += replaced ? 0 : 1;
            CHECK(names_in(at("library")) == Names({replaced ? "before" : "one"}));
            CHECK(is_there(in_temporary("maker")) == !replaced);
        }
        a.end();
        b.end();
    }
    std::printf("%d of %d times a first library\n", made, kRounds - (kRounds / 4));
    CHECK(made > 0);
    return 0;
}

/* The program "a" waits at the step @p at while "b" starts and saves, then goes on and saves too. @return On what "b"
   worked. The next start has all of it. */
static dsd_app_lists
start_while_stopped(StartStep at, bool replaced) {
    begin_anew();
    if (replaced) {
        put_before();
    }
    const Program a("a,s,w" + std::to_string(static_cast<int>(at)));
    a.await("-waits");
    const Program b("b,s,q");
    const dsd_app_lists lists = b.lists();
    a.go_on();
    /* What the one works on, the other does; and who had no lists did not hinder it. */
    CHECK(a.lists() == (lists == DSD_APP_LISTS_NONE ? DSD_APP_LISTS_LIBRARY : lists));
    a.end();
    b.end();
    const Program next("c");
    CHECK(next.lists() == DSD_APP_LISTS_LIBRARY);
    const Names names = names_in(library_checks::at("library"));
    CHECK(names.front() == (replaced ? "before" : "one") && std::count(names.begin(), names.end(), "a") == 1);
    CHECK(std::count(names.begin(), names.end(), "b") == (lists == DSD_APP_LISTS_NONE ? 0 : 1));
    next.end();
    return lists;
}

int
start_stopped() {
    const struct {
        StartStep at;
        dsd_app_lists other;
    } kSteps[] = {{StartStep::Folder, DSD_APP_LISTS_LIBRARY},   {StartStep::Looked, DSD_APP_LISTS_LIBRARY},
                  {StartStep::Shared, DSD_APP_LISTS_OLD},       {StartStep::SharedLooked, DSD_APP_LISTS_OLD},
                  {StartStep::LetGo, DSD_APP_LISTS_LIBRARY},    {StartStep::Alone, DSD_APP_LISTS_NONE},
                  {StartStep::AloneLooked, DSD_APP_LISTS_NONE}, {StartStep::Made, DSD_APP_LISTS_LIBRARY},
                  {StartStep::Shares, DSD_APP_LISTS_LIBRARY},   {StartStep::Noted, DSD_APP_LISTS_LIBRARY},
                  {StartStep::Loaded, DSD_APP_LISTS_LIBRARY},   {StartStep::Decided, DSD_APP_LISTS_LIBRARY}};

    for (const auto& step : kSteps) {
        CHECK(start_while_stopped(step.at, false) == step.other);
    }
    /* One that may not make a library, while another makes it: it does not go on with old lists. */
    for (const StartStep step : {StartStep::Folder, StartStep::Looked}) {
        begin_anew();
        const Program a("a,n,w" + std::to_string(static_cast<int>(step)));
        a.await("-waits");
        const Program b("b");
        CHECK(b.lists() == DSD_APP_LISTS_LIBRARY);
        b.end();
        a.go_on();
        CHECK(a.lists() == DSD_APP_LISTS_LIBRARY);
        a.end();
    }
    return 0;
}

/* The same with a replacement that was not finished. */
int
start_stopped_replacing() {
    const struct {
        StartStep at;
        dsd_app_lists other;
    } kSteps[] = {{StartStep::Folder, DSD_APP_LISTS_LIBRARY},      {StartStep::Looked, DSD_APP_LISTS_LIBRARY},
                  {StartStep::Alone, DSD_APP_LISTS_NONE},          {StartStep::AloneLooked, DSD_APP_LISTS_NONE},
                  {StartStep::BroughtBack, DSD_APP_LISTS_LIBRARY}, {StartStep::Shares, DSD_APP_LISTS_LIBRARY},
                  {StartStep::Decided, DSD_APP_LISTS_LIBRARY}};

    for (const auto& step : kSteps) {
        CHECK(start_while_stopped(step.at, true) == step.other);
    }
    CHECK(!is_there(in_temporary("maker")));
    return 0;
}

/* A program that ends anywhere in its start, in the middle of a file too: there is no library or a whole one, and the
   next start has one. */
int
start_killed() {
    for (const bool replaced : {false, true}) {
        const Names names = {replaced ? "before" : "one"};
        int number = 0;
        int ended = kStopped;
        do {
            begin_anew();
            if (replaced) {
                put_before();
            }
            remove_file(in_temporary("a-runs"));
            CHECK(dsd_test_mark_set(library_folder_marks(), "a-ends") == 0);
            ended = run_part("start", "a,x" + std::to_string(number++));
            CHECK(ended == 0 || ended == kStopped);
            CHECK(!is_there(at("library")) || names_in(at("library")) == names);
            remove_file(in_temporary("maker")); /* what is made now is the first again */
            /* The system may take a moment to give back the lock of a program that ended. */
            dsd_file_lock* lock = nullptr;
            CHECK(dsd_file_lock_take(at("library.takeover.lock").c_str(), 0,
                                     dsd_time_monotonic_ns() + std::uint64_t{60000000000}, &lock)
                  == DSD_FILE_LOCK_OK);
            dsd_file_lock_release(lock);
            const Program next("b");
            CHECK(next.lists() == DSD_APP_LISTS_LIBRARY);
            CHECK(names_in(at("library")) == names && files_named(".tmp.") == 0);
            CHECK(!is_there(at(kNew)) && !is_there(at(kBefore)));
            next.end();
        } while (ended != 0);
        CHECK(number > (replaced ? 8 : 24));
    }
    return 0;
}

int
start_part_of(const std::string& name, const std::string& word) {
    if (name == "sessions-not-ours") {
        check_sessions_not_ours();
        start_clean_up();
        return 0;
    }
    if (name == "hold-takeover") {
        return hold_takeover();
    }
    return name == "start" ? start_and_run(word) : -1;
}

void
start_clean_up() {
    dsd_library::start_forget_for_test();
    for (const char* const name : {"a", "b", "c"}) {
        for (const char* const mark : {"-waits", "-goes-on", "-ready", "-runs", "-ends", "-lists"}) {
            remove_file(in_temporary(std::string(name) + mark));
        }
    }
    for (const char* const name : {"old.json", "maker", "gun", "take", "taken", "drop"}) {
        remove_file(in_temporary(name));
    }
}

} // namespace library_checks
