// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/** @file
 * @brief APP_CONTROL_LIBRARY_WINDOW_*: the first library, made by the desktop window (dsd-neo/app_control/library_window.h):
 * what is in it, what is left when it cannot be made, and what a second start finds after the window was stopped anywhere
 * in between. No imported file comes twice then, but for a RadioReference pair of which one half had come; and the record
 * of a file that never came can be left. After each start the window's old stores and files are byte for byte what they
 * were. */

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/app_control/library_notices.h>
#include <dsd-neo/app_control/library_owners.h>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/app_control/library_window.h>
#include <dsd-neo/app_control/session_input.h>
#include <dsd-neo/app_control/session_message.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/runtime/config.h>
#include <exception>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../session/text_rules.h"
#include "library_checks.h"
#include "library_commit.h"
#include "library_files.h"
#include "library_folder.h"
#include "library_made.h"
#include "library_pairing.h"
#include "library_start_steps.h"
#include "library_terminal.h"
#include "second_process.h"
#include "start_plan.h"
#include "stored_json.h"
#include "stored_record_checks.h"
#include "test_env.h"
#include "withheld_file.h"

namespace library_checks {

namespace {

using dsd_library::Obstacle;
using dsd_library::Started;
using dsd_library::StartRequest;
using dsd_library::StartStep;
using dsd_library::WindowBrought;
using Files = std::map<std::string, std::string>;

/* The files of begin_window(), by what is in them: the window's, and the terminal's own. */
constexpr const char* kGroups = "id,mode,name\n1,D,County\n";
constexpr const char* kChannels = "channel,frequency\n1,851012500\n";
constexpr const char* kOwn = "id,mode,name\n2,D,Mine\n";
constexpr const char* kMap = "channel,frequency,mode,keys_hex_csv\n1,851012500,p25,keys.csv\n";
constexpr const char* kCompanion = "id,value\n01,ABCDEF0123\n";
constexpr const char* kKeys = "id,value\n02,1234567890\n";

/* The window's data folder, with '/' as Qt has it. */
std::string
window_folder() {
    std::string out = in_temporary("window \xC3\xBC");
    std::replace(out.begin(), out.end(), '\\', '/');
    return out;
}

/* A file in a folder that is made for it. put_text() replaces one, which waits for the disk. */
void
put_new(const std::string& path, const std::string& text) {
    CHECK(dsd_library::make_folders(path.substr(0, path.find_last_of("/\\"))) == 0);
    std::FILE* const fp = dsd_fopen_private(path.c_str(), "wb");
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
}

/* A file of the window, @p text with '"' for a single quote and its folder for '@'. */
void
put_store(const std::string& name, const std::string& text) {
    std::string out;
    for (const char c : text) {
        out += c == '\'' ? "\"" : c == '@' ? window_folder() : std::string(1, c);
    }
    put_new(window_folder() + "/" + name, out);
}

void
clear(const std::string& path) {
    CHECK(!is_there(path) || dsd_remove_tree(path.c_str()) == 0 || dsd_remove_file(path.c_str()) == 0);
}

/* As before the first start of the window: its lists, an import of the terminal that becomes a system, no config.ini. */
void
begin_window() {
    dsd_library::start_forget_for_test();
    for (const std::string& folder :
         {at("library"), at("library.made"), at("imports"), at("dsd-neo"), window_folder()}) {
        clear(folder);
    }
    put_store(
        "saved_systems.json",
        "[{'uid':'0a0b0c0d-0000-4000-8000-000000000001','name':'County','groupCsvPath':'@/imports/County group.csv',"
        "'chanCsvPath':'@/imports/County chan.csv','decryptionProfileUid':'p'},"
        "{'uid':'0a0b0c0d-0000-4000-8000-000000000002','name':'Own','chanCsvPath':'@/imports/bundles/b/map.csv',"
        "'groupCsvPath':'@/imports/own.csv'}]");
    put_store("scan_lists.json", "[{'uid':'l','name':'List','groupCsvPath':'@/imports/own.csv'}]");
    put_store("decryption_profiles.json", "[{'uid':'p','label':'P','keySource':'csv','legacyCsvPath':'@/imports/"
                                          "k.csv','legacyCsvHex':true,'compiled':{}}]");
    put_store(
        "imported_files.json",
        "[{'path':'@/imports/County group.csv','name':'County group.csv','type':'group','rrSid':7,'rrKind':'group'},"
        "{'path':'@/imports/County chan.csv','name':'County chan.csv','type':'chan','rrSid':7,'rrKind':'chan',"
        "'rrSiteIds':'1'},{'path':'@/imports/own.csv','name':'own.csv','type':'group'},"
        "{'path':'@/imports/bundles/b/map.csv','name':'map.csv','type':'chan','bundleRoot':'@/imports/bundles/b'},"
        "{'path':'@/imports/k.csv','name':'k.csv','type':'keysHex'}]");
    const std::string imports = window_folder() + "/imports/";
    put_new(imports + "County group.csv", kGroups);
    put_new(imports + "County chan.csv", kChannels);
    put_new(imports + "own.csv", kOwn);
    put_new(imports + "bundles/b/map.csv", kMap);
    put_new(imports + "bundles/b/keys.csv", kCompanion);
    put_new(imports + "k.csv", kKeys);
    put_new(at("imports") + kSeparator + "Metro group.csv", "terminal's");
    put_new(at("imports") + kSeparator + "Metro group.csv.rr",
            "kind = group\nsid = 9\nsystem_name = Metro\nprotocol = p25\ntune_hz = 851012500\ntrunking = 1\n");
}

/* The files below @p folder by their names, without those that a change stages and the note of whose the folder is. */
Files
files_in(const std::string& folder) {
    Files out;
    std::vector<std::string> names;
    CHECK(dsd_library::list_files(folder, &names));
    for (const std::string& name : names) {
        if (name.compare(0, 9, ".staging/") != 0 && name.compare(0, 11, "shared-with") != 0) {
            std::string path = folder;
            path.append("/").append(name);
            out[name] = text_at(path);
        }
    }
    return out;
}

/* How many files in `imports` have @p text. */
Files::difference_type
count_of(const std::string& text) {
    const Files all = files_in(at("imports"));
    return std::count_if(all.begin(), all.end(), [&text](const auto& file) { return file.second == text; });
}

/* Whether @p path, however it is spelled, is one of the files in `imports`. */
bool
is_shared(const std::string& path) {
    const Files all = files_in(at("imports"));
    dsd_file_object_t object;
    return dsd_path_object(path.c_str(), &object) == 0
           && std::any_of(all.begin(), all.end(), [&object](const auto& file) {
                  dsd_file_object_t other;
                  return dsd_path_object((at("imports") + "/" + file.first).c_str(), &other) == 0
                         && dsd_file_object_same(&object, &other) == 1;
              });
}

StartRequest
request(WindowBrought* brought, const std::string& settings = "{\"tuner/ppm\":3}") {
    StartRequest out;
    out.config_dir = library_folder_config();
    out.program = "desktop window";
    out.may_make = []() { return Obstacle(); };
    out.make = [brought, settings]() {
        dsd_library::WindowSource source;
        source.data_dir = window_folder();
        source.settings = fields(settings);
        return dsd_library::make_of_window(library_folder_config(), "desktop window", source, brought);
    };
    return out;
}

/* The file that the record @p row names in @p key, with '/' on every system: the terminal's records have the system's. */
std::string
named_file(const Row& row, const char16_t* key) {
    std::string out = dsd_session::c_text(dsd_library::text_of(dsd_library::value_in(row.fields, key)));
#ifdef _WIN32
    std::replace(out.begin(), out.end(), '\\', '/');
#endif
    return out;
}

/* Its text. */
std::string
named_text(const Row& row, const char16_t* key) {
    const std::string path = named_file(row, key);
    CHECK(is_shared(path));
    return text_at(path);
}

/* The library is there with all that both programs had, each record with its own files. */
void
check_library() {
    const dsd_library::Loaded now = dsd_library::read_folder(at("library"));
    CHECK(now.status == Status::Ok);
    const std::vector<Row>& systems = now.at(Store::Systems).stored.rows;
    CHECK(systems.size() == 3 && systems[0].uid == wide(kSystem) && systems[1].uid == wide(kSecond));
    CHECK(named_text(systems[0], u"groupCsvPath") == kGroups && named_text(systems[0], u"chanCsvPath") == kChannels);
    CHECK(dsd_library::read_system(systems[0].fields).profile_uid == u"p");
    CHECK(named_text(systems[1], u"groupCsvPath") == kOwn && named_text(systems[1], u"chanCsvPath") == kMap);
    CHECK(named_text(systems[2], u"groupCsvPath") == "terminal's");
    /* What the map names is beside it. */
    const std::string map = named_file(systems[1], u"chanCsvPath");
    CHECK(text_at(map.substr(0, map.rfind('/')) + "/keys.csv") == kCompanion);
    const std::vector<Row>& lists = now.at(Store::ScanLists).stored.rows;
    const std::vector<Row>& profiles = now.at(Store::Profiles).stored.rows;
    CHECK(lists.size() == 1 && named_text(lists[0], u"groupCsvPath") == kOwn);
    CHECK(profiles.size() == 1 && profiles[0].uid == u"p" && named_text(profiles[0], u"legacyCsvPath") == kKeys);
    dsd_library::Made made;
    CHECK(settings_of_user(now.at(Store::Settings).stored.rows.at(0).fields, &made) == "{\"tuner/ppm\":3}");
    CHECK(made.by == dsd_library::Program::Window && made.of_terminal == 1 && made.of_window == 4);
}

/* How many files `imports` has: the terminal's two; five of the window with their records, and a companion. */
constexpr std::size_t kAllFiles = 13;

/* A start of the window that has to make the library, or else, with @p why, may not. */
Started
start_now(WindowBrought* brought, dsd_app_lists_reason why = DSD_APP_LISTS_NO_REASON,
          const std::string& settings = "{\"tuner/ppm\":3}") {
    const Files before = files_in(window_folder());
    const Started started = dsd_library::start(request(brought, settings), nullptr);
    CHECK(files_in(window_folder()) == before && started.obstacle.reason == why);
    CHECK(started.source == (why == DSD_APP_LISTS_NO_REASON ? DSD_APP_LISTS_LIBRARY : DSD_APP_LISTS_OLD));
    CHECK(is_there(at("library")) == (why == DSD_APP_LISTS_NO_REASON));
    CHECK(!is_there(at("library.sessions") + kSeparator + "new"));
    return started;
}

void
find_config_there() {
    CHECK(dsd_test_isolate_env(library_folder_config()) == 0);
}

/* What a program of window_both_at_once() does at the step g_at: it sets the mark g_sets, and awaits g_awaits unless that
   is "". */
int g_at = -1;
std::string g_sets;
std::string g_awaits;

void
take_turns(StartStep step) {
    if (static_cast<int>(step) == g_at) {
        g_at = -1;
        CHECK(dsd_test_mark_set(library_folder_marks(), g_sets.c_str()) == 0);
        CHECK(g_awaits.empty() || dsd_test_mark_await(library_folder_marks(), g_awaits.c_str()) == 0);
    }
}

/* @p word: "t" for a terminal or "w" for a window, and then "1" for the first of two and "2" for the second, and its step.
   It says in the file "<t or w>-lists" what it works on, and runs until the other one works too. */
int
start_beside(const std::string& word) {
    WindowBrought brought;
    dsd_library::TerminalBrought of_terminal;
    StartRequest asked = request(&brought);
    const std::string who = word.substr(0, 1);
    if (who == "t") {
        asked.program = "terminal program";
        asked.may_make = []() { return dsd_library::terminal_may_make(window_folder(), library_folder_config()); };
        asked.make = [&of_terminal]() {
            return dsd_library::make_of_terminal(library_folder_config(), window_folder(), &of_terminal);
        };
    }
    g_at = std::stoi(word.substr(2));
    g_sets = word[1] == '1' ? "first-is" : "second-is";
    g_awaits = word[1] == '1' ? "second-is" : "";
    dsd_library::start_hook_for_test(take_turns);
    put_new(in_temporary(who + "-lists"), std::to_string(static_cast<int>(dsd_library::start(asked, nullptr).source)));
    CHECK(dsd_test_mark_set(library_folder_marks(), (who + "-runs").c_str()) == 0);
    return dsd_test_mark_await(library_folder_marks(), who == "t" ? "w-runs" : "t-runs") == 0 ? 0 : 1;
}

dsd_app_lists
lists_of(const std::string& who) {
    return static_cast<dsd_app_lists>(std::stoi(text_at(in_temporary(who + "-lists"))));
}

} // namespace

/* What goes in, and that the terminal's import is what it was. */
int
window_made() {
    find_config_there();
    begin_window();
    const std::string record = text_at(at("imports") + kSeparator + "Metro group.csv.rr");
    WindowBrought brought;
    CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE);
    check_library();
    CHECK(files_in(at("imports")).size() == kAllFiles);
    CHECK(text_at(at("imports") + kSeparator + "Metro group.csv.rr") == record);
    CHECK(brought.systems == 2 && brought.scan_lists == 1 && brought.profiles == 1 && brought.files == 5);
    CHECK(brought.terminal_systems == 1 && brought.damaged.empty() && brought.staying.empty());
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok && library.left_out().imports.empty()
          && library.left_out().window_files.empty());
    /* The terminal finds the pair by its names, and nothing by those of the user's own. */
    CHECK(text_at(at("imports") + kSeparator + "County group.csv") == kGroups);
    CHECK(text_at(at("imports") + kSeparator + "County chan.csv") == kChannels);
    CHECK(!is_there(at("imports") + kSeparator + "own.csv"));
    return 0;
}

/* The folder with the old stores is this library's once they are in it, and only then. */
int
window_pairs() {
    const std::string note = window_folder() + "/shared-with";
    const std::string config = library_folder_config();
    find_config_there();
    WindowBrought brought;
    const auto start_and_pair = [&]() {
        StartRequest asked = request(&brought);
        asked.data_dir = window_folder();
        dsd_library::pair_forget_for_test();
        CHECK(dsd_library::start(asked, nullptr).made == DSD_APP_LISTS_MADE);
        return dsd_library::pair_folder(window_folder(), config).is;
    };
    begin_window();
    CHECK(start_and_pair() == dsd_library::Pairing::Is::Ours && brought.systems == 2);
    /* Another library has what was there: only the terminal's import and the window's settings go in. */
    const std::string theirs = R"({"folders":["/else/dsd-neo"]})";
    begin_window();
    put_text(note, theirs);
    CHECK(start_and_pair() == dsd_library::Pairing::Is::Several);
    CHECK(brought.systems == 0 && brought.scan_lists == 0 && brought.terminal_systems == 1);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok && library.rows(Store::Systems).size() == 1);
    CHECK(dsd_library::read_settings(library.rows(Store::Settings)[0].fields).ppm == 3);
    /* So it is with those that were left on purpose, and the note stays. */
    begin_window();
    put_text(note, R"({"notBrought":true})");
    CHECK(start_and_pair() == dsd_library::Pairing::Is::NotBrought && brought.systems == 0);
    CHECK(text_at(note) == R"({"notBrought":true})");
    /* It cannot be told: none is made, and the next start does. */
    begin_window();
    put_text(note, "[]");
    (void)start_now(&brought, DSD_APP_LISTS_UNREADABLE);
    CHECK(text_at(note) == "[]" && dsd_remove_file(note.c_str()) == 0);
    dsd_file_lock* other = nullptr;
    CHECK(dsd_file_lock_take((note + ".lock").c_str(), 1, 0, &other) == DSD_FILE_LOCK_OK);
    library_folder_limit_waits(50);
    dsd_library::start_forget_for_test();
    (void)start_now(&brought, DSD_APP_LISTS_OTHERS_RUN);
    library_folder_limit_waits(0);
    dsd_file_lock_release(other);
    dsd_library::start_forget_for_test();
    CHECK(start_and_pair() == dsd_library::Pairing::Is::Ours);
    /* Without the note none is made, and nothing of the window's comes into the imports. */
    begin_window();
    dsd_library::step_hook_for_test([](FileStep step, const char* path) {
        errno = ENOSPC;
        return step == FileStep::Write && std::strstr(path, "shared-with") != nullptr ? StepFate::Fail : StepFate::Go;
    });
    (void)start_now(&brought, DSD_APP_LISTS_NO_ROOM);
    dsd_library::step_hook_for_test(nullptr);
    CHECK(!is_there(at("library")) && !is_there(note) && files_in(at("imports")).size() == 2);
    dsd_library::start_forget_for_test();
    CHECK(start_and_pair() == dsd_library::Pairing::Is::Ours && brought.systems == 2);
#ifndef _WIN32 /* there the folder of an open file cannot be moved */
    /* Another folder is at the path by the time the library is to get its place: it is not noted there. */
    begin_window();
    dsd_library::step_hook_for_test([](FileStep /*step*/, const char* path) {
        if (std::strstr(path, "library.sessions/new") != nullptr && !is_there(window_folder() + "-away")) {
            CHECK(dsd_move_to_free(window_folder().c_str(), (window_folder() + "-away").c_str(), DSD_PATH_TYPE_DIR)
                  == 0);
            CHECK(dsd_mkdir(window_folder().c_str(), 0700) == 0);
        }
        return StepFate::Go;
    });
    const Started started = dsd_library::start(request(&brought), nullptr);
    CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
    dsd_library::step_hook_for_test(nullptr);
    CHECK(is_there(window_folder() + "-away") && !is_there(note) && !is_there(at("library")));
    CHECK(dsd_remove_tree((window_folder() + "-away").c_str()) == 0);
#endif
    return 0;
}

/* A maker that was stopped beside its note: what became of its library is found out by whoever reads that. */
int
window_making() {
    const std::string data = window_folder();
    const std::string note = data + "/shared-with";
    const std::string config = library_folder_config();
    const std::string other = in_temporary("other");
    find_config_there();
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0);
    using dsd_library::FolderBefore;
    using Is = dsd_library::Pairing::Is;
    WindowBrought brought;
    const auto for_other = [&]() { return dsd_library::folder_before(data, other); };
    const auto pair = [&](dsd_library::WasLoaded loaded) {
        dsd_library::pair_forget_for_test();
        return dsd_library::pair_folder(data, config, loaded).is;
    };
    const auto is_making = [&]() { return text_at(note).find("\"making\"") != std::string::npos; };
    const auto stop_before_the_rename = [&]() {
        begin_window();
        library_folder_lie_about_moves(1);
        (void)start_now(&brought, DSD_APP_LISTS_NO_RIGHT);
        library_folder_lie_about_moves(0);
        dsd_library::start_forget_for_test();
        CHECK(is_making() && for_other() == FolderBefore::Free);
    };
    /* The same program begins again, with all lists. */
    stop_before_the_rename();
    CHECK(dsd_library::folder_before(data, config) == FolderBefore::Free);
    CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE && brought.systems == 2 && !is_making());
    CHECK(pair(dsd_library::WasLoaded::No) == Is::Ours && for_other() == FolderBefore::Others);
    /* It makes its library of another data folder first: that one owns nothing here. */
    stop_before_the_rename();
    StartRequest asked = request(&brought);
    asked.make = [&]() {
        dsd_library::WindowSource source;
        source.data_dir = in_temporary("data");
        return dsd_library::make_of_window(config, "desktop window", source, &brought);
    };
    CHECK(dsd_library::start(asked, nullptr).made == DSD_APP_LISTS_MADE && brought.systems == 0);
    CHECK(is_making() && for_other() == FolderBefore::Free && pair(dsd_library::WasLoaded::No) == Is::Untold);
    CHECK(pair(dsd_library::WasLoaded::Yes) == Is::NotBrought && !is_making());
    /* Stopped after the rename: the library is there, and the folder is used with it. */
    begin_window();
    dsd_library::step_hook_for_test([](FileStep step, const char* path) {
        errno = EIO;
        return step == FileStep::Write && std::strstr(path, "shared-with") != nullptr && is_there(at("library"))
                   ? StepFate::Fail
                   : StepFate::Go;
    });
    CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE && brought.systems == 2);
    dsd_library::step_hook_for_test(nullptr);
    CHECK(is_making() && for_other() == FolderBefore::Others);
    /* Its mark cannot be read, or its folder is away: nobody knows, and nothing is written. */
    const std::string mark = text_at(at("library") + "/mark");
    const std::string noted = text_at(note);
    for (const char* const text : {"", "?"}) {
        put_text(at("library") + "/mark", text);
        CHECK(for_other() == FolderBefore::Untold && dsd_library::folder_before(data, config) == FolderBefore::Untold);
        CHECK(pair(dsd_library::WasLoaded::Yes) == Is::Untold && text_at(note) == noted);
    }
    put_text(at("library") + "/mark", mark);
    put_text(note, R"({"making":{"folder":"/else/dsd-neo","mark":")" + mark + R"("}})");
    CHECK(for_other() == FolderBefore::Untold && pair(dsd_library::WasLoaded::Yes) == Is::Untold);
    put_text(note, noted);
    CHECK(pair(dsd_library::WasLoaded::No) == Is::Ours && !is_making());
    /* Another config folder begins where this one was stopped, and has the lists then. */
    stop_before_the_rename();
    dsd_library::WindowSource source;
    source.data_dir = data;
    CHECK(dsd_library::make_of_window(other, "desktop window", source, &brought).reason == DSD_APP_LISTS_NO_REASON);
    CHECK(brought.systems == 2 && for_other() == FolderBefore::Free);
    CHECK(dsd_library::folder_before(data, config) == FolderBefore::Others);
    return 0;
}

/* Settings that were damaged and mended can lack some: the library knows that. */
int
window_mended() {
    find_config_there();
    begin_window();
    WindowBrought brought;
    StartRequest asked = request(&brought);
    asked.make = [&brought]() {
        dsd_library::WindowSource source;
        source.data_dir = window_folder();
        source.settings_mended = true;
        return dsd_library::make_of_window(library_folder_config(), "desktop window", source, &brought);
    };
    CHECK(dsd_library::start(asked, nullptr).made == DSD_APP_LISTS_MADE);
    Library library(kPatientMs);
    CHECK(library.load() == Status::Ok && library.damage().all.size() == 1);
    CHECK(library.damage().all[0].store == Store::Settings
          && library.damage().all[0].why == dsd_library::Damage::Why::SettingsMended && library.damage().unsets_limit);
    /* As does a copy that an earlier start kept, which came to no library. */
    begin_window();
    put_text(window_folder() + "/my.ini.unreadable-2", "?");
    asked.make = [&brought]() {
        dsd_library::WindowSource source;
        source.data_dir = window_folder();
        source.settings_file = window_folder() + "/my.ini";
        return dsd_library::make_of_window(library_folder_config(), "desktop window", source, &brought);
    };
    CHECK(dsd_library::start(asked, nullptr).made == DSD_APP_LISTS_MADE && library.load() == Status::Ok);
    CHECK(library.damage().all.size() == 1 && library.damage().unsets_limit);
    CHECK(library.damage().all[0].why == dsd_library::Damage::Why::KeptBefore
          && library.damage().all[0].kept == "my.ini.unreadable-2");
    return 0;
}

/* Without any lists, and without a folder for imports. A damaged store holds nothing up. */
int
window_nothing() {
    find_config_there();
    begin_window();
    clear(at("imports"));
    clear(window_folder());
    CHECK(dsd_library::make_folders(window_folder()) == 0);
    put_store("scan_lists.json", "no list");
    WindowBrought brought;
    /* Not with a note of the one loss that cannot be read again. */
    dsd_library::step_hook_for_test([](FileStep step, const char* path) {
        errno = EIO;
        return step == FileStep::Read && std::strstr(path, "incomplete") != nullptr ? StepFate::Fail : StepFate::Go;
    });
    (void)start_now(&brought, DSD_APP_LISTS_UNREADABLE);
    dsd_library::step_hook_for_test(nullptr);
    dsd_library::start_forget_for_test();
    CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE);
    CHECK(brought.systems == 0 && brought.files == 0
          && brought.damaged == std::vector<std::string>({"scan_lists.json"}));
    const dsd_library::Loaded now = dsd_library::read_folder(at("library"));
    for (const Store store : {Store::Systems, Store::ScanLists, Store::Profiles, Store::Settings}) {
        CHECK(now.at(store).file == dsd_library::FileText::State::Read);
    }
    return 0;
}

/* The files are in, and the library cannot be put in its place. The next start uses them, but for one that the user
   changed meanwhile: that stays, and the file comes beside it. A RadioReference pair comes whole. */
int
window_again() {
    find_config_there();
    for (const char* const changed : {"", kOwn, kChannels}) {
        begin_window();
        WindowBrought brought;
        brought.systems = 7;
        {
            const Steps steps([](FileStep step, int /*number*/) {
                const bool are_in = step == FileStep::Replace && count_of(kOwn) > 0;
                if (are_in) { /* no other program sees the files without the library */
                    dsd_file_lock* lock = nullptr;
                    CHECK(dsd_file_lock_take(at("library.lock").c_str(), 1, 0, &lock) == DSD_FILE_LOCK_BUSY);
                }
                errno = EIO;
                return are_in ? StepFate::Fail : StepFate::Go;
            });
            (void)start_now(&brought, DSD_APP_LISTS_NO_RIGHT);
        }
        CHECK(files_in(at("imports")).size() == kAllFiles && brought.systems == 7);
        std::string edited;
        for (const auto& file : files_in(at("imports"))) {
            if (file.second == changed) {
                edited = at("imports") + "/" + file.first;
                put_new(edited, "changed by the user");
            }
        }
        dsd_library::start_forget_for_test();
        CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE && brought.systems == 2);
        check_library();
        const std::string what = changed;
        CHECK(files_in(at("imports")).size() == kAllFiles + (what.empty() ? 0 : what == kOwn ? 2 : 4));
        CHECK(count_of("changed by the user") == (what.empty() ? 0 : 1));
        CHECK(what.empty() || text_at(edited) == "changed by the user");
    }
    return 0;
}

/* The system that an import becomes starts with the antenna power that it had in the terminal: an RTL-SDR with none, also
   where the window has it on for all systems, and an Airspy as config.ini says, but for where the window's extra options
   choose the receiver, which can be another one. */
int
window_antenna_power() {
    find_config_there();

    struct Case {
        std::string input; /* in config.ini */
        std::string settings;
        bool has_power;
    };

    const std::string airspy = "source = \"airspy\"\nairspy_serial = \"1111111111111111\"\nairspy_bias_tee = true\n";
    const std::string rtl = "source = \"rtl\"\nrtl_serial = \"00000002\"\n";
    const std::string rtltcp = "source = \"rtltcp\"\nrtltcp_host = \"192.0.2.9\"\n";
    const std::string is_on = R"({"tuner/biasTee":true})";
    const std::vector<Case> cases = {
        {airspy, R"({"decode/extraArgs":"--airspy-serial 2222222222222222"})", false},
        {airspy, R"({"decode/extraArgs":"-i airspy:851M"})", false},
        {airspy, R"({"decode/extraArgs":"-v 1"})", true},
        {airspy, is_on, true},
        {airspy, "{}", true},
        {rtl, is_on, false},
        {rtl, R"({"tuner/biasTee":false})", false},
        {rtltcp, is_on, false},
        {rtltcp, "{}", false},
    };
    for (const Case& one : cases) {
        begin_window();
        put_new(at("dsd-neo") + kSeparator + "config.ini", "[input]\n" + one.input);
        WindowBrought brought;
        CHECK(start_now(&brought, DSD_APP_LISTS_NO_REASON, one.settings).made == DSD_APP_LISTS_MADE);
        CHECK(brought.terminal_systems == 1);
        dsd_library::Library library;
        CHECK(library.load() == Status::Ok && library.rows(Store::Systems).size() == 3);
        const Row& added = library.rows(Store::Systems).back();
        dsd_library::StartPlan plan;
        std::vector<dsd_library::Text> args;
        CHECK(dsd_library::plan_start(library, added, &plan).id == dsd_session::MessageId::None);
        CHECK(dsd_library::plan_arguments(plan, &args).id == dsd_session::MessageId::None);
        const auto value_of = [&args](const Text& option) {
            const auto at = std::find(args.begin(), args.end(), option);
            CHECK(at != args.end() && at + 1 != args.end());
            return *(at + 1);
        };
        if (one.input == airspy) {
            CHECK(value_of(u"--airspy-bias-tee") == (one.has_power ? u"1" : u"0"));
            CHECK(value_of(u"--airspy-serial") == u"1111111111111111"); /* all else is as config.ini has it */
        } else {
            CHECK((value_of(u"-i").find(u":bias") != Text::npos) == one.has_power);
            CHECK((added.fields.count(u"biasTee") != 0) == (one.settings == is_on)); /* else it stays unsaid */
        }
        dsd_library::start_forget_for_test();
    }
    return 0;
}

/* An import of the terminal that is the same as one of the window's is there once. It is a system unless the window has
   that very system, whatever it is called there: one that only names its files, with a profile or on another receiver, is
   another one. A pair here is used for a pair that is the same, whatever pair was asked before. */
int
window_same_imports() {
    find_config_there();
    const auto put_pair = [](const std::string& stem, const std::string& groups, const std::string& channels,
                             bool recipe) {
        const std::string more =
            std::string("partial_enc_as_de = 1\nencryption_policy = 3\n")
            + (recipe ? "system_name = Metro\nprotocol = p25\ntune_hz = 851012500\ntrunking = 1\n" : "");
        put_new(at("imports") + "/" + stem + " group.csv", groups);
        put_new(at("imports") + "/" + stem + " group.csv.rr",
                "kind = group\nsid = 7\nname = County group.csv\n" + more);
        put_new(at("imports") + "/" + stem + " chan.csv", channels);
        put_new(at("imports") + "/" + stem + " chan.csv.rr",
                "kind = chan\nsid = 7\nsite_ids = 1\nname = County chan.csv\n" + more);
    };
    const std::string site =
        "[{'name':'My county','chanCsvPath':'@/imports/County chan.csv','groupCsvPath':'@/imports/"
        "County group.csv','freqMhz':'851.0125','decodeFlag':'-ft -^','trunking':true,'rrSid':7,"
        "'rrSiteId':1,'siteName':'A','siteLat':1.5,'siteLon':2.5,'hasSitePos':true,"
        /* As the window's form saves it. */
        "'airspy':{'serial':'','gain_mode':'linearity'},'gainDb':-1,'ppm':'','hangtime':'','bandwidthKhz':-1,"
        "'biasTee':-1,'rtlSerial':'','extraArgs':'','filePath':'','decryptionProfileUid':'','encKeyType':"
        "'','encKeyConfigured':false,'encForceKey':0,'avoidSite':false,'rememberTalkgroups':true,'place':{},"
        "'keyCsvPath':'','keyCsvHex':false,'p25BandplanCsvPath':'','srcCsvPath':'','dmrChannels':[],"
        "'lastHeard':0,'radioSettings':{}";

    struct Case {
        std::string systems; /* of the window; empty for those of begin_window() */
        std::size_t windows;
        std::size_t terminals; /* Metro is one of them */
    };

    const std::vector<Case> cases = {{"[]", 0, 2},
                                     {"", 2, 2},
                                     {site + ",'sourceType':'usb','host':'192.0.2.10','port':1234}]", 1, 1},
                                     {site + ",'sourceType':'rtltcp','host':'192.0.2.10','port':1234}]", 1, 2}};
    for (const Case& one : cases) {
        begin_window();
        put_pair("County", kGroups, kChannels, true);
        if (!one.systems.empty()) {
            put_store("saved_systems.json", one.systems);
        }
        WindowBrought brought;
        CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE);
        CHECK(count_of(kGroups) == 1 && count_of(kChannels) == 1);
        CHECK(brought.terminal_systems == one.terminals && brought.files == 5);
        const dsd_library::Loaded now = dsd_library::read_folder(at("library"));
        CHECK(now.at(Store::Systems).stored.rows.size() == one.windows + one.terminals);
        dsd_library::start_forget_for_test();
    }

    /* Two pairs with one talkgroup list; the second one is here. */
    begin_window();
    const std::string rows =
        "{'path':'@/imports/A group.csv','name':'County group.csv','type':'group','rrSid':7,'rrKind':"
        "'group'},{'path':'@/imports/A chan.csv','name':'County chan.csv','type':'chan','rrSid':7,"
        "'rrKind':'chan','rrSiteIds':'1'}";
    std::string second = rows;
    for (std::size_t i = second.find("/A "); i != std::string::npos; i = second.find("/A ")) {
        second.replace(i, 3, "/B ");
    }
    put_store("saved_systems.json", "[]");
    put_store("scan_lists.json", "[]");
    put_store("decryption_profiles.json", "[]");
    put_store("imported_files.json", "[" + rows + "," + second + "]");
    put_new(window_folder() + "/imports/A group.csv", kGroups);
    put_new(window_folder() + "/imports/A chan.csv", "channel,frequency\n1,852000000\n");
    put_new(window_folder() + "/imports/B group.csv", kGroups);
    put_new(window_folder() + "/imports/B chan.csv", kChannels);
    put_pair("County", kGroups, kChannels, false);
    WindowBrought brought;
    CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE && brought.files == 4);
    CHECK(count_of(kGroups) == 2 && count_of(kChannels) == 1);
    dsd_library::start_forget_for_test();

    /* One half alone in the window, and a pair here: that is not taken apart. */
    begin_window();
    put_store("saved_systems.json", "[]");
    put_store("scan_lists.json", "[]");
    put_store("decryption_profiles.json", "[]");
    put_store("imported_files.json", "[" + rows.substr(0, rows.find("},") + 1) + "]");
    put_new(window_folder() + "/imports/A group.csv", kGroups);
    put_pair("County", kGroups, kChannels, false);
    CHECK(start_now(&brought).made == DSD_APP_LISTS_MADE && brought.files == 1);
    CHECK(count_of(kGroups) == 2 && count_of(kChannels) == 1);
    return 0;
}

/* What keeps the window from making one leaves its lists, and nothing of it in `imports`. */
int
window_reasons() {
    find_config_there();
    WindowBrought brought;
    begin_window();
    const Files before = files_in(at("imports"));
    put_store("saved_systems.json", "['" + std::string(17U << 20U, 'x') + "']");
    CHECK(start_now(&brought, DSD_APP_LISTS_TOO_LARGE).obstacle.name == "saved_systems.json");
    CHECK(files_in(at("imports")) == before);

    begin_window();
    library_folder_free_bytes(1000300); /* less than the files twice, and more than once */
    (void)start_now(&brought, DSD_APP_LISTS_NO_ROOM);
    CHECK(files_in(at("imports")) == before);
    library_folder_free_bytes(-1);

    begin_window();
    put_new(at("dsd-neo") + kSeparator + "config.ini", "[input]\nsource = \"rtl\"\n");
    const std::string csv = window_folder() + "/imports/own.csv";
    for (const std::string& file : {std::string(dsd_user_config_default_path()), csv}) {
        if (dsd_test_withhold(file.c_str()) == 0) {
            return library_folder_not_checked("a file that cannot be read: this user may read every one");
        }
        const Started started = dsd_library::start(request(&brought), nullptr);
        dsd_test_give_back();
        CHECK(started.source == DSD_APP_LISTS_OLD && started.obstacle.reason == DSD_APP_LISTS_UNREADABLE);
        CHECK(started.obstacle.name == file);
        CHECK(files_in(at("imports")) == before && !is_there(at("library")));
        dsd_library::start_forget_for_test();
    }
    (void)start_now(&brought);
    check_library();
    return 0;
}

/* Memory runs out at each of the first hundred requests and at samples of the thousands after them, with what earlier tries
   left: no library and nothing half of it, or a whole one; and no file twice. */
int
window_memory() {
    if (!can_be_short_of_memory()) {
        return library_folder_not_checked("too little memory: operator new cannot be replaced here");
    }
    find_config_there();
    begin_window();
    const std::string config = library_folder_config();
    CHECK(dsd_library::make_folders(at("library.sessions")) == 0);
    dsd_library::WindowSource source;
    source.data_dir = window_folder();
    source.settings = fields("{\"tuner/ppm\":3}");
    WindowBrought brought;
    const Files before = files_in(window_folder());
    bool failed = true;
    int without = 0;
    for (long nth = 0; failed; nth += nth < 100 ? 1 : 41) { /* there are thousands */
        bool made = false;
        failed = short_of_memory(nth, [&]() {
            try {
                made = dsd_library::make_of_window(config, "desktop window", source, &brought).reason
                       == DSD_APP_LISTS_NO_REASON;
            } catch (const std::exception&) {
                made = false; /* start() has an answer for it */
            }
        });
        CHECK(is_there(at("library")) == made && !is_there(at("library.sessions") + kSeparator + "new"));
        const std::size_t files = files_in(at("imports")).size();
        CHECK(files == 2 || files == kAllFiles);
        if (made) {
            check_library();
            clear(at("library"));
        }
        without += made ? 0 : 1;
    }
    CHECK(without > 100 && files_in(window_folder()) == before);
    return 0;
}

/* The window ends anywhere in its start, and is started again: a library with all, and no file twice but
   for half of a RadioReference pair. */
int
window_killed() {
    find_config_there();
#ifdef _WIN32
    constexpr int kStride = 3; /* two programs a step, which take long to start there */
#else
    constexpr int kStride = 1;
#endif
    int number = 0;
    int ended = kStopped;
    int with_files = 0;
    int alone = 0;
    const std::string config = library_folder_config();
    const std::string other = in_temporary("other");
    CHECK(dsd_mkdir(other.c_str(), 0700) == 0);
    do {
        begin_window();
        const Files before = files_in(window_folder());
        ended = run_part("window-until", std::to_string(number));
        number += kStride;
        CHECK((ended == 0 || ended == kStopped) && files_in(window_folder()) == before);
        const bool there = is_there(at("library"));
        if (there) {
            check_library();
        }
        CHECK(dsd_library::folder_before(window_folder(), other)
              == (there ? dsd_library::FolderBefore::Others : dsd_library::FolderBefore::Free));
        /* Stopped between the two halves of a pair: the one that came stays beside the whole pair. */
        const bool is_half = !there && count_of(kGroups) + count_of(kChannels) == 1;
        alone += is_half ? 1 : 0;
        with_files += !there && files_in(at("imports")).size() > 2 ? 1 : 0;
        CHECK(run_part("window-until", "-1") == 0);
        check_library();
        CHECK(count_of(kGroups) + count_of(kChannels) == (is_half ? 3 : 2));
        CHECK(count_of(kOwn) == 1 && count_of(kMap) == 1 && count_of(kKeys) == 1);
        const Files files = files_in(at("imports"));
        const auto records = std::count_if(files.begin(), files.end(), [](const auto& file) {
            return file.first.size() > 3 && file.first.compare(file.first.size() - 3, 3, ".rr") == 0;
        });
        CHECK(static_cast<Files::difference_type>(files.size()) - records == (is_half ? 8 : 7));
        CHECK(files_in(window_folder()) == before && !is_there(at("library.sessions") + kSeparator + "new"));
        /* Whose the folder is was noted before the library was there. */
        dsd_library::pair_forget_for_test();
        const dsd_library::Pairing::Is is = dsd_library::pair_folder(window_folder(), config).is;
        CHECK(is == dsd_library::Pairing::Is::Ours);
    } while (ended != 0);
    std::printf("%d steps, %d times files without a library, %d times half a pair\n", number, with_files, alone);
    CHECK(number > 60 && with_files > 5 / kStride && alone < with_files && (alone > 0 || kStride > 1));
    return 0;
}

/* A window and a terminal in each order: who works on old lists keeps the other from making a library, and who makes one is
   waited for. */
int
window_both_at_once() {
    struct Order {
        const char* first;
        StartStep first_at;
        const char* second;
        StartStep second_at;
        bool makes;
    };

    find_config_there();
    for (const Order& order : {Order{"t", StartStep::Decided, "w", StartStep::Decided, false},
                               Order{"t", StartStep::SharedLooked, "w", StartStep::LetGo, false},
                               Order{"w", StartStep::Decided, "t", StartStep::Decided, true},
                               Order{"w", StartStep::AloneLooked, "t", StartStep::Looked, true}}) {
        begin_window();
        const Files before = files_in(window_folder());
        for (const char* const mark : {"first-is", "second-is", "t-runs", "w-runs"}) {
            dsd_test_mark_clear(library_folder_marks(), mark);
        }
        const auto word = [](const char* who, const char* nth, StartStep step) {
            return std::string(who) + nth + std::to_string(static_cast<int>(step));
        };
        dsd_test_process* const first = start_part("window-beside", word(order.first, "1", order.first_at));
        CHECK(dsd_test_mark_await(library_folder_marks(), "first-is") == 0);
        dsd_test_process* const second = start_part("window-beside", word(order.second, "2", order.second_at));
        CHECK(dsd_test_process_wait(first) == 0 && dsd_test_process_wait(second) == 0);
        const dsd_app_lists wanted = order.makes ? DSD_APP_LISTS_LIBRARY : DSD_APP_LISTS_OLD;
        /* Who waited for the maker until its time was up works on no lists in this run. */
        CHECK(lists_of("w") == wanted
              && (lists_of("t") == wanted || (order.makes && lists_of("t") == DSD_APP_LISTS_NONE)));
        CHECK(is_there(at("library")) == order.makes && files_in(window_folder()) == before);
        CHECK(files_in(at("imports")).size() == (order.makes ? kAllFiles : 2));
        if (order.makes) {
            check_library();
        }
    }
    return 0;
}

int
window_part(const std::string& name, const std::string& word) {
    static int left;
    if (name == "window-beside") {
        return start_beside(word);
    }
    if (name != "window-until") {
        return -1;
    }
    WindowBrought brought;
    left = std::stoi(word);
    const auto end_here = [] {
        if (left-- == 0) {
            std::_Exit(kStopped);
        }
    };
    dsd_library::start_hook_for_test([](StartStep /*step*/) {
        if (left-- == 0) {
            std::_Exit(kStopped);
        }
    });
    const AllSteps steps([&end_here](int /*number*/, bool /*changes*/) {
        end_here();
        return StepFate::Go;
    });
    return dsd_library::start(request(&brought), nullptr).source == DSD_APP_LISTS_LIBRARY ? 0 : 1;
}

void
window_clean_up() {
    (void)dsd_remove_tree(window_folder().c_str());
    (void)dsd_remove_tree(at("dsd-neo").c_str());
    (void)dsd_remove_tree(at("imports").c_str());
    for (const char* const name : {"t-lists", "w-lists", "t-runs", "w-runs", "first-is", "second-is"}) {
        (void)dsd_remove_file(in_temporary(name).c_str());
    }
}

} // namespace library_checks
