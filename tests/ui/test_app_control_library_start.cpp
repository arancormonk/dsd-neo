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
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/import_files.h>
#include <dsd-neo/app_control/import_list.h>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/radioreference_import.h>
#include <exception>
#include <functional>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#include "library_checks.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_made.h"
#include "library_merge.h"
#include "library_pairing.h"
#include "library_start_steps.h"
#include "library_terminal.h"
#include "library_whole.h"
#include "second_process.h"
#include "stored_record_checks.h"
#include "terminal_systems.h"
#include "test_env.h"
#include "withheld_file.h"

#if !DSD_PLATFORM_WIN_NATIVE
#include <dsd-neo/app_control/library_notices.h>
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

using Names = std::vector<std::string>;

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
    Obstacle failed = dsd_library::build_new(library_folder_config(), {systems}, {});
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

/* ---- The terminal: imports and a config.ini, of which it makes the first library itself ---- */

/* The window's data folder of these tests. */
std::string
window_folder() {
    return in_temporary("window");
}

StartRequest
terminal_request(dsd_library::TerminalBrought* brought) {
    StartRequest out;
    out.config_dir = library_folder_config();
    out.program = "terminal program";
    out.may_make = []() { return dsd_library::terminal_may_make(window_folder(), library_folder_config()); };
    out.make = [brought]() { return dsd_library::make_of_terminal(library_folder_config(), window_folder(), brought); };
    return out;
}

/* A file that is not there yet. put_text() replaces one, which waits for the disk. */
void
put_new_text(const std::string& path, const std::string& text) {
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wbx");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
}

/* The import @p name, made of the site @p label. */
void
put_terminal_import(const std::string& name, const std::string& kind, const std::string& label) {
    put_new_text(at("imports" SEPARATOR) + name, "a list for " + name + "\n");
    put_new_text(at("imports" SEPARATOR) + name + ".rr",
                 "kind = " + kind
                     + "\nsid = 7\nsite_ids = 41\npartial_enc_as_de = 1\nsystem_name = Metro\nsite_label = " + label
                     + "\nprotocol = p25\ntune_hz = 851012500\ntrunking = 1\nscan_list = 0\nsimulcast = 0\nesk = 0\n");
}

/* The systems that come of what begin_terminal() puts there. */
Names
terminal_names() {
    return {"Metro \xE2\x80\x94 North", "Metro \xE2\x80\x94 South"};
}

/* As before the first start of a terminal: a pair and a talkgroup list that become systems, three imports that stay
   files, and a config.ini. No program shares, and there is no library. */
void
begin_terminal() {
    begin_anew();
    remove_tree(window_folder());
    remove_tree(at("imports"));
    remove_tree(at("dsd-neo"));
    for (const std::string& dir : {window_folder(), at("dsd-neo"), at("imports"), at("imports" SEPARATOR "bundles"),
                                   at("imports" SEPARATOR "bundles" SEPARATOR "b1")}) {
        CHECK(dsd_mkdir(dir.c_str(), 0700) == 0);
    }
    put_terminal_import("Metro - North group.csv", "group", "North");
    put_terminal_import("Metro - North chan.csv", "chan", "North");
    put_terminal_import("Metro - South group.csv", "group", "South");
    put_new_text(at("imports" SEPARATOR "own.csv"), "1\n");
    put_new_text(at("imports" SEPARATOR "own.csv.rr"), "kind = src\nsid = 0\n");
    put_new_text(at("imports" SEPARATOR "bad.csv"), "2\n");
    put_new_text(at("imports" SEPARATOR "bad.csv.rr"), "kind = hologram\n");
    put_new_text(at("imports" SEPARATOR "bundles" SEPARATOR "b1" SEPARATOR "names.csv"), "3\n");
    put_new_text(at("imports" SEPARATOR "bundles" SEPARATOR "b1" SEPARATOR "names.csv.rr"),
                 "kind = src\nsid = 0\nbundle = b1\n");
    put_new_text(at("dsd-neo" SEPARATOR "config.ini"),
                 "[input]\nsource = \"rtl\"\nrtl_serial = \"TEST0001\"\nrtl_gain = 20\nauto_ppm = true\n"
                 "[radioreference]\nusername = \"tester\"\napp_key = \"made-up-key\"\n");
}

/* Everything that is the user's, by name and with its bytes. */
Names
users_files() {
    Names out;
    for (const std::string& dir : {at("imports"), at("imports" SEPARATOR "bundles" SEPARATOR "b1"), at("dsd-neo")}) {
        std::vector<std::string> names;
        const auto keep = [](const char* name, void* user) {
            static_cast<std::vector<std::string>*>(user)->emplace_back(name);
            return 0;
        };
        CHECK(dsd_dir_list_all(dir.c_str(), keep, &names) == 0);
        std::transform(names.begin(), names.end(), std::back_inserter(out), [&dir](const std::string& name) {
            std::string path = dir;
            path.append(SEPARATOR).append(name);
            return path + '=' + text_at(path);
        });
    }
    std::sort(out.begin(), out.end());
    return out;
}

/* config.ini is looked for in the config folder's "dsd-neo", by this program and those that it starts. */
void
find_config_there() {
    CHECK(dsd_test_isolate_env(library_folder_config()) == 0);
    CHECK(dsd_user_config_default_path() == at("dsd-neo" SEPARATOR "config.ini"));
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

/* On no lists because of @p why, where a library is or was: nothing was made, and the next start can do all. */
void
check_none(const Started& started, dsd_app_lists_reason why, const std::string& name) {
    CHECK(started.source == DSD_APP_LISTS_NONE && dsd_library::source() == DSD_APP_LISTS_NONE);
    CHECK(started.obstacle.reason == why && started.obstacle.name == name);
    CHECK(started.made == DSD_APP_LISTS_NOT_MADE && started.loaded == Status::NotShared);
    CHECK(!is_there(at("library")) && !is_there(at(kNew)) && takeover_is_free(false));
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

/* The terminal's library in the folder @p dir is there with all of its stores, each as it was made; @p more: another
   program added a system by now. */
void
check_terminal_library(const std::string& dir, bool more = false) {
    const dsd_library::Loaded now = dsd_library::read_folder(dir);
    CHECK(now.status == Status::Ok);
    for (const dsd_library::LoadedStore& store : now.stores) {
        CHECK(store.file == dsd_library::FileText::State::Read && store.stored.state == State::Whole);
    }
    Names names = names_in(dir);
    CHECK(names.size() == (more ? 3U : 2U));
    names.resize(2);
    CHECK(names == terminal_names());
    CHECK(now.at(Store::ScanLists).stored.rows.empty() && now.at(Store::Profiles).stored.rows.empty());
    dsd_library::Made made;
    CHECK(settings_of_user(now.at(Store::Settings).stored.rows.front().fields, &made)
          == R"({"decode/autoPpm":true,"rr/appKey":"made-up-key","rr/username":"tester"})");
    CHECK(made.by == dsd_library::Program::Terminal && made.of_terminal == 2 && made.of_window == 0);
    /* The list of the user's own is none that is missing. */
    CHECK(made.left.imports.size() == 1 && made.left.imports[0].why == dsd_library::StaysFile::Unreadable);
}

/* Waits until the system has given back the locks of a program that ended without letting go of them. */
void
await_locks() {
    for (const char* const name : {"library.takeover.lock", "library.lock"}) {
        dsd_file_lock* lock = nullptr;
        CHECK(dsd_file_lock_take(at(name).c_str(), 0, dsd_time_monotonic_ns() + std::uint64_t{60000000000}, &lock)
              == DSD_FILE_LOCK_OK);
        dsd_file_lock_release(lock);
    }
}

/* ---- The other program ---- */

std::string g_name;
int g_wait_at = -1;
int g_steps_left = -1;
bool g_old_window; /* what it saves goes into the window's own store */

/* "a,w3": a program with the name "a" that waits at the first step 3 until it is told to go on. */
void
wait_at_step(StartStep step) {
    if (static_cast<int>(step) == g_wait_at) {
        g_wait_at = -1;
        CHECK(dsd_test_mark_set(library_folder_marks(), (g_name + "-waits").c_str()) == 0);
        CHECK(dsd_test_mark_await(library_folder_marks(), (g_name + "-goes-on").c_str()) == 0);
    }
}

/* Whether a step on the file @p path is one that was made on another store before: the four are written, read and put in
   place by the same code, one after the other, so what stops or fails at each step does so on the first alone. */
bool
is_repeated(const std::string& path) {
    const auto names = {"scan_lists.json", "decryption_profiles.json", "settings.json"};
    return std::any_of(names.begin(), names.end(),
                       [&path](const char* name) { return path.find(name) != std::string::npos; });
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
    } else if (g_old_window) {
        put_text(window_folder() + SEPARATOR "saved_systems.json", kOldList);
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
    dsd_library::TerminalBrought brought;
    asked.program = "desktop window";
    bool saves = false;
    bool gun = false;
    bool looks_again = false;
    g_name = word.substr(0, word.find(','));
    for (std::size_t i = word.find(','); i != std::string::npos; i = word.find(',', i + 1)) {
        const char what = word[i + 1];
        const int number = what == 'w' || what == 'x' ? std::stoi(word.substr(i + 2)) : 0;
        saves = saves || what == 's';
        gun = gun || what == 'g';
        looks_again = looks_again || what == 'l';
        g_wait_at = what == 'w' ? number : g_wait_at;
        g_steps_left = what == 'x' ? number : g_steps_left;
        if (what == 'q') { /* who holds a lock now does not give it back */
            library_folder_limit_waits(300);
        } else if (what == 'd') {
            asked.config_dir = deeper_folder();
            asked.make = nullptr;
        } else if (what == 'j') {
            asked.only_joins = true;
        } else if (what == 't') {
            asked = terminal_request(&brought);
        } else if (what == 'n' || what == 'o') {
            g_old_window = what == 'o';
            asked.may_make = []() { return Obstacle{DSD_APP_LISTS_WINDOW_STORES, "saved_systems.json"}; };
        }
    }
    if (g_steps_left >= 0) {
        dsd_library::start_hook_for_test([](StartStep /*step*/) { end_at_step(); });
        dsd_library::step_hook_for_test([](FileStep /*step*/, const char* path) {
            if (!is_repeated(path)) {
                end_at_step();
            }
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
    if (looks_again) { /* another library is there by now, and empty */
        const std::string mark = library.mark();
        CHECK(dsd_test_mark_await(marks.c_str(), (g_name + "-goes-on").c_str()) == 0);
        CHECK(library.load() == Status::Ok && library.mark() != mark && library.rows(Store::Systems).empty());
        CHECK(dsd_test_mark_set(marks.c_str(), (g_name + "-waits").c_str()) == 0);
    }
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

/* Where the system has the window's settings; "" for no answer of its own. */
std::string g_settings_dir;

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
    /* As long as it is there nobody makes a library in it, so the old lists can be changed. */
    CHECK(dsd_app_old_lists_may_change(nullptr) == 1 && text_at(asked.config_dir).empty());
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
    for (int reason = DSD_APP_LISTS_WINDOW_STORES; reason <= DSD_APP_LISTS_THERE_NOW; reason++) {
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
        return dsd_library::build_new(library_folder_config(), {settings}, {});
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
        return dsd_library::build_new(library_folder_config(), {lists}, {});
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
        const Started with_before = start_now(); /* who was on a library gets no old lists again */
        CHECK(with_before.source == DSD_APP_LISTS_NONE && with_before.obstacle.reason == why);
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

constexpr int kRefused = 10;
constexpr int kMadeAnyway = 11;

static int g_full_at;
static int g_disk_steps;

static StepFate
disk_full_at_step(FileStep step, const char* path) {
    errno = ENOSPC;
    return is_repeated(path) || g_disk_steps++ != g_full_at ? StepFate::Go
           : step == FileStep::Close                        ? StepFate::DoneButFails /* a stream is gone either way */
                                                            : StepFate::Fail;
}

/* A start in a program that does not share yet, on a disk that is full at one step, and the next one if that made
   nothing. "7": the step 7; "t7": of the terminal's start. @return 0 when there are not so many steps. */
static int
disk_full_part(const std::string& word) {
    const bool terminal = word[0] == 't';
    const int number = std::stoi(word.substr(terminal ? 1 : 0));
    dsd_library::TerminalBrought brought;
    const StartRequest asked = terminal ? terminal_request(&brought) : request();
    if (terminal) {
        begin_terminal();
    } else {
        begin_anew();
    }
    const Names before = terminal ? users_files() : Names();
    const auto check_made = [&](const Started& started, dsd_app_lists_made made) {
        check_library(started, made, terminal ? terminal_names() : Names({"one"}));
        if (terminal) {
            check_terminal_library(at("library"));
            CHECK(brought.systems == 2 && users_files() == before);
        }
    };
    CHECK(dsd_managed_is_shared() == 0);
    g_full_at = number;
    dsd_library::step_hook_for_test(disk_full_at_step);
    Started started = dsd_library::start(asked, nullptr);
    dsd_library::step_hook_for_test(nullptr);
    const int count = g_disk_steps;
    if (started.source == DSD_APP_LISTS_LIBRARY && !is_there(at("library.made"))) {
        /* Its mark could not be read just then: the next start leaves the word. */
        CHECK(started.made == DSD_APP_LISTS_MADE);
        if (terminal) {
            check_terminal_library(at("library"));
        }
        dsd_library::start_forget_for_test();
        check_made(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NOT_MADE);
    } else if (started.source == DSD_APP_LISTS_LIBRARY) {
        check_made(started, DSD_APP_LISTS_MADE);
    } else {
        check_old(started, started.obstacle.reason, started.obstacle.name, true);
        CHECK(started.obstacle.reason == DSD_APP_LISTS_NO_ROOM || started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
        CHECK(dsd_managed_is_shared() == 0 && brought.systems == 0 && (!terminal || users_files() == before));
        dsd_library::start_forget_for_test();
        check_made(dsd_library::start(asked, nullptr), DSD_APP_LISTS_MADE);
        dsd_library::start_forget_for_test();
        return kRefused;
    }
    dsd_library::start_forget_for_test();
    return number < count ? kMadeAnyway : 0;
}

/* How often a full disk stops a start, each in a program of its own. */
static int
count_refused(const std::string& whose) {
    int refused = 0;
    int answer = kRefused;
    for (int number = 0; answer != 0; ++number) {
        answer = run_part("disk-full", whose + std::to_string(number));
        CHECK(answer == 0 || answer == kRefused || answer == kMadeAnyway);
        refused += answer == kRefused ? 1 : 0;
    }
    return refused;
}

/* The disk is full at each step of making it: old lists and nothing left behind, or a library that is whole. */
int
start_disk_full() {
    CHECK(count_refused("") >= 9); /* two files of four steps each, and the folder's rename */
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
    check_none(start_now(), DSD_APP_LISTS_UNREADABLE, config + "/library.sessions/before");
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
    check_none(start_now(), DSD_APP_LISTS_NO_RIGHT, config + "/library.sessions/before");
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
    StartRequest asked = request();
    asked.data_dir = in_temporary("data");
    Started started = dsd_library::start(asked, &library);
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && started.loaded == Status::Busy);
    CHECK(!is_there(asked.data_dir)); /* whose that is is noted once the library was read */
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

/* Where nothing may be made or shared: with another user's folders, and without a config folder. The lock is not even
   asked for, so the one who has the right can make a library meanwhile. */
int
start_stays_out() {
    const std::string config = library_folder_config();
    const std::string data = in_temporary("data");
    const auto stays_out = [](const StartRequest& asked, dsd_app_lists_reason why, const std::string& name) {
        dsd_library::start_forget_for_test();
        const int waits = library_folder_waits();
        const Started started = dsd_library::start(asked, nullptr);
        CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == why && started.obstacle.name == name);
        CHECK(library_folder_waits() == waits && dsd_managed_is_shared() == 0 && g_asked == 0 && g_makers == 0);
    };
    StartRequest asked = request();
    asked.data_dir = data;
    begin_anew();
    remove_file(at("library.takeover.lock"));
    library_folder_give_away(config.c_str());
    stays_out(asked, DSD_APP_LISTS_OTHER_OWNER, config);
    /* As with sudo beside a library, and where the folder is not there yet: it goes by the one above it. */
    put_library();
    stays_out(asked, DSD_APP_LISTS_OTHER_OWNER, config);
    remove_tree(at("library"));
    asked.config_dir = at("not there") + SEPARATOR "deeper";
    stays_out(asked, DSD_APP_LISTS_OTHER_OWNER, asked.config_dir);
    CHECK(dsd_library::is_other_users(config) && dsd_library::is_other_users(asked.config_dir));
    CHECK(!is_there(at("not there")));
    asked.config_dir = config;
    library_folder_give_away(data.c_str());
    CHECK(dsd_mkdir(data.c_str(), 0700) == 0);
    stays_out(asked, DSD_APP_LISTS_OTHER_OWNER, data);
    library_folder_give_away("");
    CHECK(!dsd_library::is_other_users(data) && !dsd_library::is_other_users(asked.config_dir));
    CHECK(!dsd_library::is_other_users(at("not there") + SEPARATOR "deeper") && !is_there(at("not there")));
    CHECK(dsd_library::is_other_users("") && dsd_library::is_other_users("not there"));
    CHECK(dsd_rmdir(data.c_str()) == 0);
    /* No HOME, or one that is no absolute path. */
    asked.config_dir = "";
    stays_out(asked, DSD_APP_LISTS_NO_RIGHT, "");
    /* Nor one that can be another folder for the next one who opens it, or once a step of it was made. */
    std::vector<std::string> paths = {"config/dsd-neo", at("not there") + "/../other", "", "./other", ".."};
#ifdef _WIN32
    paths.insert(paths.end(), {"\\config", "/config", "C:config", "C:", config + "\\..\\config"});
#else
    paths.insert(paths.end(), {"\\config", "C:\\config", "C:/config"});
#endif
    for (const std::string& path : paths) {
        asked.config_dir = path;
        asked.data_dir = data;
        stays_out(asked, DSD_APP_LISTS_NO_RIGHT, dsd_library::without_dots(path));
        CHECK(dsd_library::is_other_users(path) && dsd_library::probe(path) == dsd_library::Present::Untold);
        asked.config_dir = config;
        asked.data_dir = path;
        asked.data_dir_untold = path.empty(); /* that alone is none that was left out */
        stays_out(asked, DSD_APP_LISTS_NO_RIGHT, dsd_library::without_dots(path));
        asked.data_dir_untold = false;
    }
#ifdef _WIN32
    CHECK(dsd_library::is_plain_path("\\\\server\\share\\a") && dsd_library::is_root("//server/share"));
    CHECK(!dsd_library::is_plain_path("\\\\server") && !dsd_library::is_plain_path("//server/"));
    CHECK(dsd_library::is_root("C:") && dsd_library::is_root("C:\\") && !dsd_library::is_root("//server/share/a"));
#endif
    CHECK(dsd_library::without_dots("/a/./b/.") == "/a/b/" && dsd_library::without_dots("/.") == "/");
    CHECK(dsd_library::without_dots("./a..") == "a.." && dsd_library::without_dots(".").empty());
    CHECK(!is_there("config") && !is_there(at("library.takeover.lock")) && !is_there(data));
    CHECK(!is_there(at("not there")) && !is_there(at("other")));
    return 0;
}

/* A step "." leads nowhere else, so it is taken out: both programs name one folder then. */
int
start_dots() {
    begin_anew();
    StartRequest asked = request();
    asked.config_dir = library_folder_config() + std::string("/.");
    asked.data_dir = in_temporary("./data");
    check_library(dsd_library::start(asked, nullptr), DSD_APP_LISTS_MADE, {"one"});
    CHECK(std::string(dsd_managed_config_dir()).back() != '.');
    CHECK(dsd_library::probe(asked.config_dir) == dsd_library::Present::Library);
    CHECK(!dsd_library::is_other_users(asked.config_dir) && is_there(in_temporary("data/shared-with")));
    return 0;
}

/* Who made its folders since has asked before that whose they are, and the start goes by it, not by what it would see
   itself. */
int
start_owner_told() {
    using Is = dsd_library::FolderOwner::Is;
    const std::string config = library_folder_config();
    const std::string data = in_temporary("data");
    StartRequest asked = request();
    asked.data_dir = data;
    begin_anew();
    remove_file(at("library.takeover.lock"));
    CHECK(dsd_library::find_owner(config, data).is == Is::Ours && dsd_library::find_owner(config, "").is == Is::Ours);
    library_folder_give_away(data.c_str());
    CHECK(dsd_mkdir(data.c_str(), 0700) == 0);
    asked.owner = dsd_library::find_owner(config, data);
    CHECK(asked.owner.is == Is::Others && asked.owner.folder == data);
    library_folder_give_away("");
    dsd_library::start_forget_for_test();
    Started started = dsd_library::start(asked, nullptr);
    CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_OTHER_OWNER);
    CHECK(started.obstacle.name == data && g_asked == 0 && g_makers == 0 && !is_there(at("library.takeover.lock")));
    asked.owner = dsd_library::find_owner("not there", data);
    CHECK(asked.owner.is == Is::Untold && asked.owner.folder == "not there");
    put_library();
    dsd_library::start_forget_for_test();
    started = dsd_library::start(asked, nullptr);
    CHECK(started.source == DSD_APP_LISTS_NONE && started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
    CHECK(started.obstacle.name == "not there" && !is_there(data + "/shared-with"));
    asked.owner = dsd_library::FolderOwner();
    dsd_library::start_forget_for_test();
    CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_LIBRARY);
    return 0;
}

/* Whose a folder is cannot be told: nothing is made there. The old lists are for where no library is or was, and only
   as long as none comes. */
int
start_owner_untold() {
    const std::string config = library_folder_config();
    const std::string data = in_temporary("data");
    StartRequest asked = request();
    asked.data_dir = data;
    const auto starts = [&](dsd_app_lists source, const std::string& name) {
        dsd_library::start_forget_for_test();
        const Started started = dsd_library::start(asked, nullptr);
        CHECK(started.source == source && started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
        CHECK(started.obstacle.name == name && dsd_managed_is_shared() == 0 && g_asked == 0 && g_makers == 0);
        CHECK(!is_there(data + "/shared-with"));
    };
    CHECK(dsd_mkdir(data.c_str(), 0700) == 0);
    for (const std::string& hidden : {data, config}) {
        begin_anew();
        remove_file(at("library.takeover.lock"));
        library_folder_hide_owner(hidden.c_str());
        CHECK(dsd_library::is_other_users(hidden));
        starts(DSD_APP_LISTS_OLD, hidden);
        CHECK(!is_there(at("library.takeover.lock")));
        /* Each change asks for the lock, which is for whoever can tell that the config folder is this user's. */
        dsd_app_lists_reason why = DSD_APP_LISTS_NO_REASON;
        CHECK(dsd_app_old_lists_may_change(&why) == (hidden == data ? 1 : 0));
        CHECK(is_there(at("library.takeover.lock")) == (hidden == data));
        starts(DSD_APP_LISTS_OLD, hidden);
        put_library();
        CHECK(dsd_app_old_lists_may_change(&why) == 0 && why == DSD_APP_LISTS_THERE_NOW);
        starts(DSD_APP_LISTS_NONE, hidden);
        library_folder_hide_owner("");
        CHECK(names_in(at("library")).empty());
    }
    CHECK(dsd_rmdir(data.c_str()) == 0);
    /* A config folder behind a link that leads nowhere now: a library can be there. */
    asked.config_dir = in_temporary("away");
    asked.data_dir = "";
    asked.only_joins = true;
    if (library_folder_link(at("nowhere").c_str(), asked.config_dir.c_str()) != 0) {
        CHECK(dsd_library::probe(asked.config_dir) == dsd_library::Present::Untold);
        CHECK(dsd_library::is_other_users(asked.config_dir + "/dsd-neo"));
        starts(DSD_APP_LISTS_NONE, asked.config_dir);
        asked.config_dir += "/dsd-neo";
        starts(DSD_APP_LISTS_NONE, asked.config_dir);
        remove_link(in_temporary("away"));
    }
    return 0;
}

/* A file with the name of the library says nothing of the window's old lists: they can still be brought later. */
int
start_stray_file() {
    const std::string data = in_temporary("data");
    StartRequest asked = request();
    asked.data_dir = data;
    begin_anew();
    CHECK(dsd_mkdir(data.c_str(), 0700) == 0);
    put_text(data + "/saved_systems.json", "[]");
    put_text(at("library"), "mine");
    const Started started = dsd_library::start(asked, nullptr);
    CHECK(started.source == DSD_APP_LISTS_LIBRARY && started.loaded == Status::CannotRead);
    CHECK(!is_there(data + "/shared-with"));
    CHECK(dsd_library::pair_folder(data, asked.config_dir).is == dsd_library::Pairing::Is::Untold);
    CHECK(!is_there(data + "/shared-with"));
    remove_file(at("library"));
    dsd_library::pair_forget_for_test();
    begin_anew();
    put_library();
    /* Nor is that noted for one who has not loaded the library. */
    CHECK(dsd_library::pair_folder(data, asked.config_dir).is == dsd_library::Pairing::Is::Untold);
    CHECK(!is_there(data + "/shared-with"));
    dsd_library::pair_forget_for_test();
    CHECK(dsd_library::start(asked, nullptr).loaded == Status::Ok);
    CHECK(text_at(data + "/shared-with") == R"({"notBrought":true})");
    return 0;
}

/* On old lists without the lock: each change asks for it again. What may be saved, and what would stay behind. */
int
start_old_lists_changed() {
    const auto may_change = [](dsd_app_lists_reason expected) {
        dsd_app_lists_reason why = DSD_APP_LISTS_TOO_LARGE;
        const int may = dsd_app_old_lists_may_change(&why);
        CHECK(why == expected && may == (expected == DSD_APP_LISTS_NO_REASON ? 1 : 0));
        CHECK(dsd_app_old_lists_may_change(nullptr) == may);
    };
    const auto start_without_lock = [](int how) {
        begin_anew();
        library_folder_fail_look("", 0);
        library_folder_break_locks(how);
        const Started started = start_now();
        CHECK(started.source == DSD_APP_LISTS_OLD);
    };
    /* Before a start, and with the lock. */
    begin_anew();
    may_change(DSD_APP_LISTS_NO_REASON);
    CHECK(!dsd_library::has_asked());
    StartRequest asked = request();
    asked.may_make = nullptr;
    CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_OLD && dsd_library::has_asked());
    may_change(DSD_APP_LISTS_NO_REASON);
    CHECK(!takeover_is_free(false));
    /* A run that only joined stands in nobody's way, and asks for it at its first change: somebody can have been there
       since. */
    asked.only_joins = true;
    const auto join = [&asked]() {
        begin_anew();
        CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_OLD && takeover_is_free(false));
    };
    join();
    put_library();
    may_change(DSD_APP_LISTS_THERE_NOW);
    CHECK(takeover_is_free(false));
    join();
    may_change(DSD_APP_LISTS_NO_REASON);
    CHECK(!takeover_is_free(false) && takeover_is_free(true));
    /* No locks there. */
    start_without_lock(1);
    may_change(DSD_APP_LISTS_NO_REASON);
    library_folder_break_locks(0);
    may_change(DSD_APP_LISTS_NO_REASON);
    CHECK(takeover_is_free(false));
    /* A full disk: nothing, until there is room. Then the lock is had and kept. */
    start_without_lock(4);
    may_change(DSD_APP_LISTS_NO_ROOM);
    library_folder_break_locks(0);
    may_change(DSD_APP_LISTS_NO_REASON);
    CHECK(!takeover_is_free(false) && takeover_is_free(true));
    /* Room again, and somebody was there first: with a library, with one that is brought back, or that is gone. */
    const auto by_then = [&](const std::function<void()>& put) {
        for (const int how : {4, 3}) {
            start_without_lock(how);
            put();
            may_change(DSD_APP_LISTS_THERE_NOW);
            library_folder_break_locks(0);
            may_change(DSD_APP_LISTS_THERE_NOW);
            CHECK(takeover_is_free(false));
        }
    };
    by_then(put_library);
    by_then(put_before);
    by_then([]() { put_text(at("library.made"), ""); });
    by_then([]() { library_folder_fail_look("/library", 0); });
    library_folder_fail_look("", 0);
    /* Somebody is making one now. */
    start_without_lock(4);
    library_folder_break_locks(0);
    dsd_file_lock* alone = nullptr;
    CHECK(dsd_file_lock_take(at("library.takeover.lock").c_str(), 0, 0, &alone) == DSD_FILE_LOCK_OK);
    may_change(DSD_APP_LISTS_OTHERS_RUN);
    dsd_file_lock_release(alone);
    may_change(DSD_APP_LISTS_NO_REASON);
    /* The imports ask at each change. */
    library_folder_limit_waits(0);
    start_without_lock(4);
    const std::string csv = at("imports/list.csv");
    CHECK(is_there(at("imports")) || dsd_mkdir(at("imports").c_str(), 0700) == 0);
    put_text(csv, "1,D,One\n");
    const auto refused = [&csv](const char* why) {
        static const char k_text[] = "id,mode,name\n1,D,Two\n";
        dsd_rr_provenance record = {};
        dsd_app_import_file file = {};
        file.path = csv.c_str();
        file.text = k_text;
        file.len = sizeof k_text - 1;
        file.prov = &record;
        CHECK(dsd_app_import_install(&file, 1, nullptr) == DSD_APP_IMPORT_NOT_NOW);
        CHECK(std::strstr(dsd_managed_refusal(), why) != nullptr);
        CHECK(dsd_app_import_replace_checked(csv.c_str(), k_text, sizeof k_text - 1, 0, nullptr)
              == DSD_APP_IMPORT_NOT_NOW);
        CHECK(dsd_app_import_remove(csv.c_str()) == DSD_APP_IMPORT_KEPT && text_at(csv) == "1,D,One\n");
        dsd_app_import_delete_payload request = {};
        DSD_SNPRINTF(request.name, sizeof request.name, "%s", "Metro");
        DSD_SNPRINTF(request.group.path, sizeof request.group.path, "%s", csv.c_str());
        char said[DSD_APP_IMPORT_DELETE_TEXT_MAX];
        CHECK(dsd_app_import_delete(&request, said, sizeof said) == -1 && text_at(csv) == "1,D,One\n");
        CHECK(std::strncmp(said, "Not deleted: ", 13) == 0 && std::strstr(said, why) != nullptr);
        CHECK(dsd_app_import_provenance_write(csv.c_str(), &record) == -1 && !is_there(csv + ".rr"));
        CHECK(dsd_app_imports_held(at("imports").c_str()) == 1);
    };
    refused("free some space");
    put_library();
    library_folder_break_locks(0);
    refused("start DSD-neo again");
    remove_tree(at("library"));
    CHECK(dsd_app_import_remove(csv.c_str()) == DSD_APP_IMPORT_REMOVED && !takeover_is_free(false));
    /* One that only joined, and a library that another program made since. */
    join();
    put_text(csv, "1,D,One\n");
    put_library();
    refused("start DSD-neo again");
    remove_tree(at("library"));
    /* A start that failed before it began works on no lists, and its imports are not changed either. */
    dsd_library::start_forget_for_test();
    dsd_app_imports_set_guard(nullptr);
    CHECK(dsd_library::start_in_c([]() -> StartRequest { throw std::runtime_error("no memory"); }).lists
          == DSD_APP_LISTS_NONE);
    refused("unavailable");
    remove_file(csv);
    /* No right, and nothing there; a lock that fails for no reason that lasts. */
    start_without_lock(3);
    may_change(DSD_APP_LISTS_NO_REASON);
    library_folder_break_locks(2);
    may_change(DSD_APP_LISTS_THERE_NOW);
    library_folder_break_locks(0);
    may_change(DSD_APP_LISTS_NO_REASON);
    CHECK(!takeover_is_free(false));
    /* On the library there are no old lists to change, and on none neither. */
    begin_anew();
    check_library(start_now(), DSD_APP_LISTS_MADE, {"one"});
    may_change(DSD_APP_LISTS_THERE_NOW);
    dsd_library::start_forget_for_test();
    remove_tree(at("library"));
    CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_NONE);
    may_change(DSD_APP_LISTS_THERE_NOW);
    put_text(csv, "1,D,One\n");
    refused("unavailable");
    /* They ask before anything is written beside the file. */
    static const auto files = []() {
        int count = 0;
        const auto add = [](const char* /*name*/, void* user) {
            ++*static_cast<int*>(user);
            return 0;
        };
        CHECK(dsd_dir_list_all(at("imports").c_str(), add, &count) == 0);
        return count;
    };
    static const int before = files();
    dsd_app_imports_set_guard([]() -> const char* {
        CHECK(files() == before);
        return "unavailable";
    });
    refused("unavailable");
    dsd_app_imports_set_guard(nullptr);
    remove_file(csv);
    return 0;
}

/* A run without a screen: it uses what is there, and makes nothing, whatever is missing. */
int
start_only_joins() {
    StartRequest asked = request();
    asked.only_joins = true;
    begin_anew();
    remove_file(at("library.takeover.lock"));
    check_old(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NO_REASON, "", false);
    CHECK(!is_there(at("library.takeover.lock")) && takeover_is_free(false));
    asked.config_dir = at("not there");
    dsd_library::start_forget_for_test();
    CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_OLD && !is_there(asked.config_dir));
    asked.config_dir = library_folder_config();
    /* A library that is there, and one that is brought back. */
    begin_anew();
    put_before();
    check_library(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NOT_MADE, {"before"});
    dsd_library::start_forget_for_test();
    check_library(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NOT_MADE, {"before"});
    /* One that was removed by hand: the next one with a screen begins it anew. */
    dsd_library::start_forget_for_test();
    remove_tree(at("library"));
    check_none(dsd_library::start(asked, nullptr), DSD_APP_LISTS_GONE,
               library_folder_config() + std::string("/library"));
    check_library(start_now(), DSD_APP_LISTS_EMPTIED, {});
    /* One that comes while it looks is joined. */
    for (const bool was_removed : {false, true}) {
        begin_anew();
        if (was_removed) {
            put_text(at("library.made"), "");
        }
        dsd_library::start_hook_for_test([](StartStep step) {
            if (step == StartStep::Looked && !is_there(at("library"))) {
                put_library();
            }
        });
        check_library(dsd_library::start(asked, nullptr), DSD_APP_LISTS_NOT_MADE, {});
        dsd_library::start_hook_for_test(nullptr);
    }
    /* One that cannot be brought back is the reason, with the word that there was one and without. */
    for (const bool was_removed : {false, true}) {
        begin_anew();
        put_before();
        if (was_removed) {
            put_text(at("library.made"), "");
        }
        library_folder_lie_about_moves(1);
        const Started started = dsd_library::start(asked, nullptr);
        library_folder_lie_about_moves(0);
        CHECK(started.source == DSD_APP_LISTS_NONE && started.obstacle.reason == DSD_APP_LISTS_NO_RIGHT);
        CHECK(is_there(at(kBefore)) && !is_there(at("library")));
    }
    begin_anew();
#if !DSD_PLATFORM_WIN_NATIVE
    /* It changes nothing where it makes nothing. */
    struct stat st = {};
    put_sessions();
    CHECK(::chmod(at("library.sessions").c_str(), 0755) == 0);
    CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_OLD);
    CHECK(::stat(at("library.sessions").c_str(), &st) == 0);
    CHECK(library_folder_keeps_modes() == 0 || (st.st_mode & 0777) == 0755);
    CHECK(::chmod(at("library.sessions").c_str(), 0700) == 0);
#endif
    CHECK(g_asked == 0 && g_makers == 0);
    return 0;
}

/* What a program does before it starts: it looks, and nothing is another one after that. */
int
start_probe() {
    using dsd_library::Present;
    const std::string config = library_folder_config();
    const auto probe = [&config]() { return dsd_library::probe(config); };
    begin_anew();
    remove_tree(at("library.sessions"));
    CHECK(probe() == Present::Nothing && dsd_library::probe(at("not there")) == Present::Nothing);
    CHECK(!is_there(at("library.sessions")) && !is_there(at("not there")) && !is_there(at("library.takeover.lock")));
    put_text(at("library.made"), "");
    CHECK(probe() == Present::Made);
    put_before();
    CHECK(probe() == Present::Before);
#if !DSD_PLATFORM_WIN_NATIVE
    struct stat st = {};
    CHECK(::chmod(at("library.sessions").c_str(), 0755) == 0 && probe() == Present::Before);
    CHECK(::stat(at("library.sessions").c_str(), &st) == 0);
    CHECK(library_folder_keeps_modes() == 0 || (st.st_mode & 0777) == 0755);
    CHECK(::chmod(at("library.sessions").c_str(), 0700) == 0);
#endif
    put_library();
    CHECK(probe() == Present::Library);
    remove_tree(at("library"));
    for (const char* const name : {"/library", "/library.sessions", "/library.sessions/before"}) {
        library_folder_fail_look(name, 0);
        CHECK(probe() == Present::Untold);
        library_folder_fail_look("", 0);
    }
    remove_tree(at(kBefore));
    library_folder_fail_look("/library.made", 0);
    CHECK(probe() == Present::Untold);
    library_folder_fail_look("", 0);
    return 0;
}

/* Every start on a library notes whose the data folder is, whatever else this program does with it. */
int
start_pairs() {
    const std::string data = in_temporary("data");
    StartRequest asked = request();
    asked.data_dir = data;
    begin_anew();
    asked.may_make = nullptr;
    CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_OLD && !is_there(data));
    for (const bool joins : {false, true}) {
        begin_anew();
        put_library();
        remove_tree(data);
        dsd_library::pair_forget_for_test();
        asked.only_joins = joins;
        CHECK(dsd_library::start(asked, nullptr).source == DSD_APP_LISTS_LIBRARY);
        CHECK(is_there(data + "/shared-with"));
    }
    CHECK(dsd_library::pair_folder(data, library_folder_config()).is == dsd_library::Pairing::Is::Ours);
    return 0;
}

/* A service without a screen runs on the library while that is removed by hand, and the window starts: one library, with
   the note, and the service goes on. So does one that started in between, on no lists. */
int
start_beside_a_service() {
    begin_anew();
    put_library();
    const Program service("a,j,s,l");
    CHECK(service.lists() == DSD_APP_LISTS_LIBRARY);
    CHECK(names_in(at("library")) == Names({"a"}));
    remove_tree(at("library"));
    const Program late("b,j,s");
    CHECK(late.lists() == DSD_APP_LISTS_NONE && !is_there(at("library")));
    Library library(kPatientMs);
    const Started started = dsd_library::start(request(), &library);
    check_library(started, DSD_APP_LISTS_EMPTIED, {});
    CHECK(library.damage().all.size() == 4 && library.damage().all[0].why == dsd_library::Damage::Why::BeganEmpty);
    CHECK(text_at(old_list()) == kOldList && g_makers == 0);
    service.go_on();
    service.await("-waits");
    service.end();
    late.end();
    return 0;
}

int
start_brought_back() {
    const Peer peer;
    begin_anew();
    put_before();
    /* It cannot be renamed: no lists, and it stays for the next start. */
    {
        const Steps steps([](FileStep step, int /*number*/) {
            errno = EIO;
            return step == FileStep::Replace ? StepFate::Fail : StepFate::Go;
        });
        const Started started = start_now();
        check_none(started, DSD_APP_LISTS_NO_RIGHT, library_folder_config() + std::string("/library.sessions/before"));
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
    remove_file(store_file(Store::Profiles));
    dsd_library::start_forget_for_test();
    CHECK(start_now().source == DSD_APP_LISTS_LIBRARY && names_in(at(kBefore)) == Names({"before"}));
    /* Else the replacement was finished: it goes, and does not come back when the library is removed by hand. */
    put_text(store_file(Store::Profiles), "[]");
    dsd_library::start_forget_for_test();
    check_library(start_now(), DSD_APP_LISTS_NOT_MADE, {});
    CHECK(!is_there(at("library.sessions" SEPARATOR "old-1")));
    remove_tree(at("library"));
    dsd_library::start_forget_for_test();
    /* Not with a note of it that is not what it was to be. */
    dsd_library::step_hook_for_test([](FileStep step, const char* path) {
        errno = EIO;
        return step == FileStep::Read && std::strstr(path, "incomplete") != nullptr ? StepFate::Fail : StepFate::Go;
    });
    CHECK(start_now().obstacle.reason == DSD_APP_LISTS_UNREADABLE && !is_there(at("library")));
    dsd_library::step_hook_for_test(nullptr);
    dsd_library::start_forget_for_test();
    check_library(start_now(), DSD_APP_LISTS_EMPTIED, {});
    CHECK(text_at(loss_note_file()).find(R"("store":"systems","why":"beganEmpty"},{)") != std::string::npos);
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
    CHECK(now.at(Store::Systems).stored.state == State::Missing && now.at(Store::Systems).stored.rows.empty());
    CHECK(now.at(Store::Profiles).stored.state == State::Damaged && now.at(Store::Profiles).stored.rows.size() == 1);
    const std::vector<Row>& rows = now.at(Store::ScanLists).stored.rows;
    CHECK(rows.size() == 3 && !rows[0].uid.empty() && rows[1].uid == u"a" && rows[2].uid != u"a");
    CHECK(now.at(Store::ScanLists).given.lost);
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
    /* What fails once it is on the library changes nothing of that. */
    begin_anew();
    put_library();
    const auto with_library = []() { throw std::runtime_error("no memory"); };
    CHECK(dsd_library::start_in_c([]() { return request(); }, with_library).lists == DSD_APP_LISTS_LIBRARY);
    CHECK(dsd_library::source() == DSD_APP_LISTS_LIBRARY);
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
    const Started started = start_now();
    library_folder_limit_waits(0);
    CHECK(started.source == DSD_APP_LISTS_NONE && started.obstacle.reason == DSD_APP_LISTS_OTHERS_RUN);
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
            await_locks();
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

/* ---- The terminal's first library ---- */

/* A start of the terminal in this program, which is watched: it shares only once the library is there, and has the
   lock between the programs from before the first look at an import until then. */
static Started
start_terminal_watched(dsd_library::TerminalBrought* brought, Library* library) {
    static bool locked;
    locked = false;
    dsd_library::start_hook_for_test(
        [](StartStep /*step*/) { CHECK(dsd_managed_is_shared() == 0 || is_there(at("library"))); });
    int seen = 0;
    const Steps steps([&seen](FileStep step, int /*number*/) {
        CHECK(is_there(at("library")) || dsd_managed_is_shared() == 0);
        locked = locked || step == FileStep::Locked;
        if (locked && !is_there(at("library"))) {
            dsd_file_lock* lock = nullptr;
            CHECK(dsd_file_lock_take(at("library.lock").c_str(), 1, 0, &lock) == DSD_FILE_LOCK_BUSY);
            seen++;
        }
        return StepFate::Go;
    });
    Started started = dsd_library::start(terminal_request(brought), library);
    dsd_library::start_hook_for_test(nullptr);
    CHECK(seen > 20); /* five files of four steps each */
    return started;
}

/* The library has what terminal_systems() makes of the imports as every program lists them that shares. */
int
start_terminal_made() {
    find_config_there();
    begin_terminal();
    const Names before = users_files();
    dsd_library::TerminalBrought brought;
    Library library(kPatientMs);
    check_library(start_terminal_watched(&brought, &library), DSD_APP_LISTS_MADE, terminal_names());
    CHECK(users_files() == before);
    CHECK(brought.systems == 2 && brought.staying[static_cast<std::size_t>(dsd_library::StaysFile::OtherKind)] == 2
          && brought.staying[static_cast<std::size_t>(dsd_library::StaysFile::Unreadable)] == 1);

    dsd_app_import_list imports = {};
    CHECK(dsd_app_import_list_read(&imports) == DSD_APP_IMPORTS_READ);
    const dsd_library::TerminalSystems wanted = dsd_library::terminal_systems(imports);
    dsd_app_import_list_free(&imports);
    CHECK(brought.staying == wanted.staying);
    const std::vector<Row>& rows = library.rows(Store::Systems);
    CHECK(rows.size() == 2 && wanted.systems.size() == 2 && !rows[0].uid.empty() && !rows[1].uid.empty());
    CHECK(rows[0].uid != rows[1].uid);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        Fields fields_there = rows[i].fields;
        CHECK(fields_there.erase(u"uid") == 1 && fields_there == wanted.systems[i].fields);
    }
    dsd_library::Made made;
    CHECK(wanted.settings.size() == 3
          && settings_of_user(library.rows(Store::Settings).front().fields, &made) == object(wanted.settings));
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        CHECK(is_there(store_file(store)) && library.state(store) == State::Whole);
    }
    CHECK(library.rows(Store::ScanLists).empty() && library.rows(Store::Profiles).empty());
    CHECK(text_at(store_file(Store::ScanLists)) == text_at(store_file(Store::Profiles)));

    /* It is made once: what comes later is not brought. */
    put_terminal_import("Metro - West group.csv", "group", "West");
    dsd_library::start_forget_for_test();
    check_library(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_NOT_MADE, terminal_names());
    return 0;
}

/* What another program changes right before it gives the lock back is in the library: nothing was read before. */
int
start_terminal_changed() {
    find_config_there();
    begin_terminal();
    library_folder_before_lock([]() {
        const std::string path = at("imports" SEPARATOR "Metro - South group.csv.rr");
        std::string text = text_at(path);
        const std::size_t place = text.find("851012500");
        CHECK(place != std::string::npos);
        put_text(path, text.replace(place, 9, "852025000"));
    });
    dsd_library::TerminalBrought brought;
    Library library(kPatientMs);
    CHECK(dsd_library::start(terminal_request(&brought), &library).made == DSD_APP_LISTS_MADE);
    const std::vector<Row>& rows = library.rows(Store::Systems);
    CHECK(rows.size() == 2 && object(rows[0].fields).find("\"851.0125\"") != std::string::npos
          && object(rows[1].fields).find("\"852.025\"") != std::string::npos);
    return 0;
}

/* Without imports and a config.ini it is empty, and has all its stores. */
int
start_terminal_nothing() {
    find_config_there();
    begin_terminal();
    remove_tree(at("imports"));
    remove_tree(at("dsd-neo"));
    remove_tree(window_folder());
    dsd_library::TerminalBrought brought;
    brought.systems = 5;
    check_library(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_MADE, {});
    CHECK(brought.systems == 0 && brought.staying == dsd_library::TerminalBrought().staying);
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        CHECK(is_there(store_file(store)));
    }
    CHECK(!is_there(at("imports")) && !is_there(at("dsd-neo")));
    return 0;
}

/* The terminal starts and stays on its old lists because of @p why, sharing nothing, and with all as it was. */
static void
check_terminal_old(dsd_app_lists_reason why, const std::string& name) {
    const Names before = users_files();
    dsd_library::TerminalBrought brought;
    brought.systems = 5;
    check_old(dsd_library::start(terminal_request(&brought), nullptr), why, name, true);
    CHECK(users_files() == before && dsd_managed_is_shared() == 0 && brought.systems == 5);
    dsd_library::start_forget_for_test();
}

/* A window folder that nobody can tell, or reach now, may have old lists. */
static void
check_window_folder_told() {
    const auto asked = [](const std::string& name) {
        const Obstacle told = dsd_library::terminal_may_make(in_temporary(name), library_folder_config());
        CHECK(told.reason == DSD_APP_LISTS_NO_REASON || told.reason == DSD_APP_LISTS_WINDOW_STORES);
        CHECK(told.name.empty());
        return told.reason == DSD_APP_LISTS_NO_REASON;
    };
    begin_terminal();
    CHECK(asked("window") && asked("none") && asked("none" SEPARATOR "dsd-neo") && asked("window" SEPARATOR "..more"));
#ifndef _WIN32
    CHECK(asked("a\\..") && asked("window/a\\..\\b")); /* one name each */
#endif
    CHECK(!asked("window" SEPARATOR ".." SEPARATOR "window") && !asked("window" SEPARATOR ".."));
    const std::string link = in_temporary("link");
    if (library_folder_link(in_temporary("away").c_str(), link.c_str()) == 0) {
        (void)library_folder_not_checked("a link that leads nowhere: there can be none here");
        return;
    }
    CHECK(!asked("link") && !asked("link" SEPARATOR "dsd-neo" SEPARATOR "DSD-neo"));
    CHECK(dsd_mkdir(in_temporary("away").c_str(), 0700) == 0);
    CHECK(asked("link") && asked("link" SEPARATOR "dsd-neo" SEPARATOR "DSD-neo"));
    put_text(in_temporary("away" SEPARATOR "scan_lists.json"), "[]");
    CHECK(dsd_library::terminal_may_make(link, library_folder_config()).name == link + "/scan_lists.json");
    remove_link(link);
    remove_tree(in_temporary("away"));
}

/* While something cannot be read none is made, and the next start makes it of the same files. In a program that does not
   share yet; @p word: "config", or "record" for that of an import. */
static int
unread_part(const std::string& word) {
    const std::string config = at("dsd-neo" SEPARATOR "config.ini");
    const std::string file = word == "config" ? config : at("imports" SEPARATOR "own.csv.rr");
    const std::string name = word == "config" ? config : library_folder_config() + std::string("/imports");
    begin_terminal();
    const Names before = users_files();
    dsd_library::TerminalBrought brought;
    if (dsd_test_withhold(file.c_str()) == 0) {
        return library_folder_not_checked("a file that cannot be read: this user may read every one");
    }
    const Started started = dsd_library::start(terminal_request(&brought), nullptr);
    dsd_test_give_back();
    check_old(started, DSD_APP_LISTS_UNREADABLE, name, true);
    CHECK(dsd_managed_is_shared() == 0 && brought.systems == 0 && users_files() == before);
    dsd_library::start_forget_for_test();
    check_library(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_MADE, terminal_names());
    check_terminal_library(at("library"));
    CHECK(brought.systems == 2 && users_files() == before);
    dsd_library::start_forget_for_test();
    return 0;
}

/* Each thing that says that the window was used here is left to the window, in both folders and where the system puts
   its settings. */
int
start_terminal_leaves() {
    find_config_there();
    remove_file(at("library.lock"));
    const std::string data = window_folder();
    const std::string config = library_folder_config();
    const std::string by_system = in_temporary("by system");
    CHECK(dsd_mkdir(by_system.c_str(), 0700) == 0);
    g_settings_dir = by_system;
    std::vector<std::string> signs = {data + "/shared-with", data + "/window.lock"};
    for (const char* const store : {"saved_systems.json", "scan_lists.json", "decryption_profiles.json",
                                    "imported_files.json", "signal-search-ranges.json"}) {
        signs.push_back(data + '/' + store);
        signs.push_back(data + '/' + store + ".unreadable-1");
        signs.push_back(data + '/' + store + ".unreadable-99");
    }
    for (const std::string& place : {config, by_system}) {
        for (const char* const name : {"/dsd-neo-app.ini", "/dsd-neo-app.ini.unreadable-2", "/window.lock"}) {
            signs.push_back(place + name);
        }
    }
    for (const std::string& sign : signs) {
        begin_terminal();
        put_text(sign, R"({"notBrought":true})");
        check_terminal_old(DSD_APP_LISTS_WINDOW_STORES, sign);
        CHECK(text_at(sign) == R"({"notBrought":true})");
        remove_file(sign);
    }
    /* The other folder with settings cannot be told, or is behind a link that leads nowhere now. */
    g_settings_dir = "?";
    begin_terminal();
    check_terminal_old(DSD_APP_LISTS_UNREADABLE, "dsd-neo-app.ini");
    g_settings_dir = by_system + "/away/dsd-neo";
    if (library_folder_link(at("nowhere").c_str(), (by_system + "/away").c_str()) != 0) {
        begin_terminal();
        check_terminal_old(DSD_APP_LISTS_UNREADABLE, g_settings_dir);
        remove_link(by_system + "/away");
    }
    g_settings_dir = by_system;
    begin_terminal();
    put_text(data + "/shared-with", "{");
    check_terminal_old(DSD_APP_LISTS_UNREADABLE, data + "/shared-with");
    /* It is another config folder's: then what is there is in that library, and this one gets the terminal's own. */
    begin_terminal();
    const std::string theirs = R"({"folders":["/else/dsd-neo"]})";
    put_text(data + "/shared-with", theirs);
    put_text(data + "/saved_systems.json", "[]");
    dsd_library::TerminalBrought brought;
    StartRequest asked = terminal_request(&brought);
    asked.data_dir = data;
    dsd_library::pair_forget_for_test();
    check_library(dsd_library::start(asked, nullptr), DSD_APP_LISTS_MADE, terminal_names());
    CHECK(dsd_library::pair_folder(data, config).is == dsd_library::Pairing::Is::Several);
    CHECK(text_at(data + "/shared-with").find("/else/dsd-neo") != std::string::npos);
    /* Else the folder is this library's, and that is noted by the maker, before anybody asks. */
    begin_terminal();
    dsd_library::pair_forget_for_test();
    check_library(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_MADE, terminal_names());
    CHECK(text_at(data + "/shared-with").find("\"folders\"") != std::string::npos);
    CHECK(dsd_library::pair_folder(data, config).is == dsd_library::Pairing::Is::Ours);
    remove_tree(by_system);
    return 0;
}

/* The same in the terminal's own folders, as its main() asks for it. */
int
start_terminal_in_c() {
    find_config_there();
    const std::string config = at("dsd-neo");
    const std::string data = window_folder();
    g_user_data_dir = data.c_str();
    begin_terminal();
    move_in_config("imports", "dsd-neo" SEPARATOR "imports");
    const auto start = [](int screen, int first) {
        dsd_library::start_forget_for_test();
        return dsd_app_library_start_terminal(screen, first);
    };
    /* Not without a screen, nor where no first one is to be made. */
    CHECK(start(0, 1).lists == DSD_APP_LISTS_OLD && start(1, 0).lists == DSD_APP_LISTS_OLD);
    CHECK(!is_there(config + "/library") && !is_there(data + "/shared-with"));
    library_folder_give_away(data.c_str());
    dsd_app_library_started started = start(1, 1);
    CHECK(started.lists == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_OTHER_OWNER);
    library_folder_give_away("");
    put_text(data + "/scan_lists.json", "[]");
    started = start(1, 1);
    CHECK(started.lists == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_WINDOW_STORES);
    remove_file(data + "/scan_lists.json");
    started = start(1, 1);
    CHECK(started.lists == DSD_APP_LISTS_LIBRARY && started.made == DSD_APP_LISTS_MADE && started.readable == 1);
    CHECK(names_in(config + "/library") == terminal_names() && is_there(data + "/shared-with"));
    CHECK(start(0, 0).lists == DSD_APP_LISTS_LIBRARY);
    /* Where the data folder cannot be told nothing is shared. */
    g_user_data_dir = nullptr;
    CHECK(start(1, 1).lists == DSD_APP_LISTS_OLD);
    library_folder_leave_by((config + "/library.lock").c_str());
    return 0;
}

int
start_terminal_reasons() {
    find_config_there();
    remove_file(at("library.lock"));
    for (const char* const name : {"saved_systems.json", "scan_lists.json", "decryption_profiles.json",
                                   "imported_files.json", "signal-search-ranges.json"}) {
        begin_terminal();
        put_text(window_folder() + SEPARATOR + name, "[]");
        check_terminal_old(DSD_APP_LISTS_WINDOW_STORES, window_folder() + '/' + name);
        if (std::string(name) == "scan_lists.json") {
            /* A restore under way puts stores there. */
            CHECK(dsd_mkdir((window_folder() + SEPARATOR "restore-pending").c_str(), 0700) == 0);
            check_terminal_old(DSD_APP_LISTS_WINDOW_STORES, window_folder() + '/' + name);
            remove_file(window_folder() + SEPARATOR + name);
            check_terminal_old(DSD_APP_LISTS_RESTORE_WAITS, window_folder() + "/restore-pending");
        }
    }
    begin_terminal();
    library_folder_fail_look("imported_files.json", 0);
    check_terminal_old(DSD_APP_LISTS_UNREADABLE, window_folder() + "/imported_files.json");
    library_folder_fail_look("", 0);
    CHECK(dsd_library::terminal_may_make("", library_folder_config()).reason == DSD_APP_LISTS_WINDOW_STORES);
    CHECK(!is_there(at("library.lock"))); /* so far nothing was tried */
    check_window_folder_told();

    /* A store that comes while the library is made. */
    {
        const Steps steps([](FileStep step, int /*number*/) {
            if (step == FileStep::Locked) {
                put_text(window_folder() + SEPARATOR "scan_lists.json", "[]");
            }
            return StepFate::Go;
        });
        check_terminal_old(DSD_APP_LISTS_WINDOW_STORES, window_folder() + "/scan_lists.json");
    }

    /* Another program that shares changes an import. */
    begin_terminal();
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_file_lock_take(at("library.lock").c_str(), 0, 0, &lock) == DSD_FILE_LOCK_OK);
    library_folder_limit_waits(200);
    check_terminal_old(DSD_APP_LISTS_OTHERS_RUN, "");
    library_folder_limit_waits(0);
    dsd_file_lock_release(lock);

    /* The imports cannot be listed: a file is in their place. */
    remove_tree(at("imports"));
    put_text(at("imports"), "mine");
    dsd_library::TerminalBrought brought;
    check_old(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_UNREADABLE,
              library_folder_config() + std::string("/imports"), true);
    CHECK(text_at(at("imports")) == "mine" && dsd_managed_is_shared() == 0);
    remove_file(at("imports"));

    /* What cannot be read now, though it is there. */
    dsd_library::start_forget_for_test(); /* what this program holds, those would wait for */
    for (const char* const what : {"config", "record"}) {
        const int answer = run_part("unread", what);
        CHECK(answer == 0 || answer == 77); /* or it said why not */
    }

    /* The window writes its settings always, so they do not count. */
    begin_terminal();
    put_text(window_folder() + SEPARATOR "settings.ini", "x");
    check_library(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_MADE, terminal_names());
    return 0;
}

int
start_terminal_disk_full() {
    find_config_there();
    CHECK(count_refused("t") >= 9); /* a store and the mark, four steps each, and the folder's rename */
    return 0;
}

/* Memory runs out anywhere: no library and nothing left of it, or a whole one. */
int
start_terminal_memory() {
    if (!can_be_short_of_memory()) {
        return library_folder_not_checked("too little memory: operator new cannot be replaced here");
    }
    find_config_there();
    begin_terminal();
    put_sessions();
    const std::string config = library_folder_config();
    const std::string window = window_folder();
    const Names before = users_files();
    dsd_library::TerminalBrought brought;
    bool failed = true;
    bool made = false;
    long nth = 0;
    int without = 0;
    while (failed) {
        made = false;
        failed = short_of_memory(nth, [&]() {
            try {
                made = dsd_library::make_of_terminal(config, window, &brought).reason == DSD_APP_LISTS_NO_REASON;
            } catch (const std::exception&) {
                made = false; /* start() has an answer for it */
            }
        });
        CHECK(!is_there(at(kNew)) && is_there(at("library")) == made && brought.systems == (made ? 2U : 0U));
        if (made) {
            const std::string systems = text_at(store_file(Store::Systems));
            check_terminal_library(at("library"));
            CHECK(systems.find("\"uid\"") != systems.rfind("\"uid\"")); /* nobody has to give them later */
            remove_tree(at("library"));
            brought = dsd_library::TerminalBrought();
        }
        without += made ? 0 : 1;
        nth += nth < 200 ? 1 : 7; /* there are thousands */
    }
    CHECK(made); /* with all the memory there is, after all that failed */
    CHECK(without > 100 && users_files() == before && dsd_managed_is_shared() == 0);
    return 0;
}

/* What is wrong in itself does not hold it up: the imports stay files. */
int
start_terminal_wrong() {
    find_config_there();
    for (const char* const text : {"version = 2\n", "include = \"none.ini\"\n", "[input]\nif_hz = 12000\n"}) {
        begin_terminal();
        put_text(at("dsd-neo" SEPARATOR "config.ini"), text);
        dsd_library::TerminalBrought brought;
        check_library(dsd_library::start(terminal_request(&brought), nullptr), DSD_APP_LISTS_MADE, {});
        CHECK(brought.systems == 0
              && brought.staying[static_cast<std::size_t>(dsd_library::StaysFile::ConfigNotRead)] == 2);
        dsd_library::start_forget_for_test();
    }
    return 0;
}

/* A terminal that ends anywhere in its start, and is started again. */
int
start_terminal_killed() {
    find_config_there();
    int number = 0;
    int ended = kStopped;
    do {
        begin_terminal();
        const Names before = users_files();
        remove_file(in_temporary("a-runs"));
        CHECK(dsd_test_mark_set(library_folder_marks(), "a-ends") == 0);
        ended = run_part("start", "a,t,x" + std::to_string(number++));
        CHECK(ended == 0 || ended == kStopped);
        const bool there = is_there(at("library"));
        if (there) {
            check_terminal_library(at("library"));
        }
        await_locks();
        const std::string mark = text_at(at("library" SEPARATOR "mark"));
        const Program next("b,t");
        CHECK(next.lists() == DSD_APP_LISTS_LIBRARY);
        check_terminal_library(at("library"));
        CHECK(!there || text_at(at("library" SEPARATOR "mark")) == mark); /* and is not made again */
        CHECK(!is_there(at(kNew)) && files_named(".tmp.") == 0 && users_files() == before);
        next.end();
    } while (ended != 0);
    std::printf("%d steps\n", number);
    CHECK(number > 24);
    return 0;
}

/* Two terminals at the same moment, or a terminal and a window that has nothing yet, does not make a library and saves
   its first system: one library that both work on, or old lists for both. */
int
start_terminal_both_at_once() {
    constexpr int kRounds = 25;
    int made = 0;
    int old = 0;
    find_config_there();
    for (int round = 0; round < kRounds; ++round) {
        const bool window = round % 2 != 0;
        begin_terminal();
        const Names before = users_files();
        remove_file(in_temporary("gun"));
        const Program a("a,t,g");
        const Program b(window ? "b,o,s,g" : "b,t,g");
        a.await("-ready");
        b.await("-ready");
        CHECK(dsd_test_mark_set(library_folder_marks(), "gun") == 0);
        const dsd_app_lists lists = a.lists();
        CHECK(lists == b.lists() && lists != DSD_APP_LISTS_NONE);
        CHECK(is_there(at("library")) == (lists == DSD_APP_LISTS_LIBRARY));
        const bool saved = is_there(window_folder() + SEPARATOR "saved_systems.json");
        CHECK(saved == (window && lists == DSD_APP_LISTS_OLD));
        if (lists == DSD_APP_LISTS_LIBRARY) {
            check_terminal_library(at("library"), window);
            made++;
        }
        a.end();
        b.end();
        if (saved) { /* from now on only the window can make it */
            const Program next("c,t");
            CHECK(next.lists() == DSD_APP_LISTS_OLD && !is_there(at("library")));
            next.end();
            old++;
        }
        CHECK(users_files() == before && !is_there(at(kNew)));
    }
    std::printf("%d times a library, %d times the window's old lists\n", made, old);
    CHECK(made > 0);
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
    if (name == "unread") {
        return unread_part(word);
    }
    if (name == "disk-full") {
        return disk_full_part(word);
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
    for (const std::string& folder : {window_folder(), at("imports"), at("dsd-neo")}) {
        (void)dsd_remove_tree(folder.c_str());
    }
    for (const char* const name : {"old.json", "maker", "gun", "take", "taken", "drop"}) {
        remove_file(in_temporary(name));
    }
}

} // namespace library_checks

extern "C" int
test_user_settings_dir(char* out, std::size_t out_size) {
    if (library_checks::g_settings_dir.size() < 2) {
        errno = library_checks::g_settings_dir.empty() ? ENOTSUP : ENOENT;
        return -1;
    }
    DSD_SNPRINTF(out, out_size, "%s", library_checks::g_settings_dir.c_str());
    return 0;
}
