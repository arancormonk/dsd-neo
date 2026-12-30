// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The storage limit of the call recordings without the window (dsd-neo/app_control/recording_tidy.h), in one
 * program and between two real ones. One case per run, named by the first argument; "--second <part> <folder> <word>"
 * is how a case starts this program again. UI_QT_RECORDING_TIDY has the same folders with the window's own store.
 *
 * Locks, the opening and the removal of files, the uploads and both clocks go through the test (tests/CMakeLists.txt).
 */

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <string>
#include <vector>

#include "recording_folder_host.h"
#include "recording_tidy_host.h"
#include "second_process.h"
#include "stored_record_checks.h"

namespace {

using Names = std::vector<std::string>;
using Answer = dsd_app_tidy_answer;

/* When everything here happens. */
constexpr std::int64_t kNow = 1790000000;
constexpr const char* kSystem = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr const char* kOldTemp = "TEMP_20260921_010203_00000000000000AA_1.wav";

int run(int argc, char** argv);
std::string g_word; /* the second program's last argument */

/* ---- The folders ---- */

std::string
root() {
    return std::string(host_dir()) + "/data/Call recordings";
}

std::string
at(const std::string& name) {
    return root() + "/" + name;
}

std::string
config() {
    return std::string(host_dir()) + "/config";
}

bool
is_there(const std::string& path) {
    return dsd_path_exists_nofollow(path.c_str()) == 1;
}

void
make_dir(const std::string& path) {
    CHECK(dsd_mkdir(path.c_str(), 0700) == 0);
}

void
put_text(const std::string& path, const std::string& text, const char* mode = "wb") {
    std::FILE* const fp = dsd_fopen_private(path.c_str(), mode);
    CHECK(fp != nullptr && std::fwrite(text.data(), 1, text.size(), fp) == text.size() && std::fclose(fp) == 0);
}

/* A file of the size @p size, written at @p time. */
void
put_file(const std::string& path, std::size_t size, std::int64_t time) {
    put_text(path, std::string(size, 'w'));
    tidy_host_set_time(path.c_str(), time);
}

/* A recording folder with an owner. */
void
make(const std::string& folder) {
    make_dir(at(folder));
    put_text(at(folder) + "/folder.json",
             R"({"kind":"saved","name":"Site A","uid":")" + std::string(kSystem) + "\"}\n");
}

std::string
line_of(const std::string& id, const std::string& file, std::int64_t start) {
    return R"({"v":1,"type":"publish","t":1,"id":")" + id + R"(","file":")" + file + R"(","start":)"
           + std::to_string(start) + "}\n";
}

void
journal(const std::string& folder, const std::string& text) {
    put_text(at(folder) + "/recordings.jsonl", text, "ab");
}

/* The recording @p file of 1,000 bytes in @p folder, which began @p age seconds ago. */
void
record(const std::string& folder, const std::string& file, std::int64_t age, std::size_t size = 1000) {
    put_file(at(folder) + "/" + file, size, kNow - age);
    journal(folder, line_of(std::to_string(std::hash<std::string>()(folder + "/" + file)), file, kNow - age));
}

/* "1" to "5" in @p folder, "1" the oldest, 1,000 seconds apart, the last one two hours old. */
void
record_five(const std::string& folder) {
    for (int i = 1; i <= 5; ++i) {
        record(folder, std::to_string(i), 7200 + 1000 * (5 - i));
    }
}

int
add_name(const char* name, void* user) {
    static_cast<Names*>(user)->push_back(name);
    return 0;
}

/* @p names in order, with a blank between. */
std::string
joined(Names* names) {
    std::sort(names->begin(), names->end());
    std::string out;
    for (const std::string& name : *names) {
        out += (out.empty() ? "" : " ") + name;
    }
    return out;
}

/* The files in @p folder but for those the programs keep there, as joined() has them. */
std::string
left(const std::string& folder) {
    Names names;
    CHECK(dsd_dir_list(at(folder).c_str(), add_name, &names) == 0);
    names.erase(std::remove_if(names.begin(), names.end(),
                               [](const std::string& name) {
                                   return name == "folder.json" || name == "recordings.jsonl"
                                          || name == "recordings.lock";
                               }),
                names.end());
    return joined(&names);
}

/* ---- The saved systems ---- */

/* As a program saves them: another file each time. */
void
save_systems(const std::string& json) {
    const std::string path = config() + "/library/saved_systems.json";
    put_text(path + ".put", json);
    CHECK(dsd_replace_file_with_temp((path + ".put").c_str(), path.c_str()) == 0);
}

std::string
json_text(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        out += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
    }
    return out + "\"";
}

std::string
system_playing(const std::string& path, const char* source = "file") {
    return R"([{"uid":")" + std::string(kSystem) + R"(","name":"Replay","sourceType":")" + source + R"(","filePath":)"
           + json_text(path) + "}]";
}

void
make_library() {
    make_dir(config());
    make_dir(config() + "/library");
    put_text(config() + "/library/mark", "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
}

/* The root and a library without systems, shared by this program. A second program is started before that. */
void
begin() {
    make_dir(std::string(host_dir()) + "/data");
    make_dir(root());
    make_library();
    tidy_host_now(kNow);
}

void
share() {
    tidy_host_share(config().c_str());
}

void
start_empty() {
    host_remove(root().c_str());
    make_dir(root());
}

/* ---- One pass ---- */

/* What a case has the program answer, and do then. */
Names g_played;
bool g_can_tell = true;
int g_asked = 0; /* how often what is played was asked for: once for a count, once before a removal */
std::function<void()> g_when_asked;
std::function<bool()> g_stop;
std::function<bool(const std::string& path)> g_uploads;

struct Pass {
    explicit Pass(std::int64_t limit, const std::string& in = root()) {
        dsd_app_tidy_request request = {};
        g_asked = 0;
        request.root = in.c_str();
        request.limit = limit;
        request.played = [](void* user, dsd_app_tidy_path_fn add, void* to) {
            g_asked++;
            if (g_when_asked) {
                g_when_asked();
            }
            for (const std::string& path : *static_cast<const Names*>(user)) {
                add(to, path.c_str());
            }
            return g_can_tell ? 0 : -1;
        };
        request.stop = [](void* /*user*/) { return g_stop && g_stop() ? 1 : 0; };
        request.user = &g_played;
        tidy_host_uploads([](const char* path) { return g_uploads && g_uploads(path) ? 1 : 0; });
        answer = dsd_app_recording_tidy(&request, &removed);
    }

    Answer answer;
    std::size_t removed = 0;
};

/* One pass that removes @p removed and answers @p answer. */
void
tidy(std::int64_t limit, Answer answer, std::size_t removed) {
    const Pass pass(limit);
    if (pass.answer != answer || pass.removed != removed) {
        DSD_FPRINTF(stderr, "answer %d, %zu removed; not %d, %zu\n", static_cast<int>(pass.answer), pass.removed,
                    static_cast<int>(answer), removed);
    }
    CHECK(pass.answer == answer && pass.removed == removed);
}

/* What was logged; one thread. */
std::string g_log;

void
keep_log(dsd_neo_log_level_t /*level*/, const char* text, void* /*ctx*/) {
    g_log += text;
}

int
times_logged(const std::string& part) {
    int times = 0;
    for (std::size_t found = g_log.find(part); found != std::string::npos; found = g_log.find(part, found + 1)) {
        times++;
    }
    return times;
}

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

/* What a program that is gone held can be had, after a moment on Windows. */
void
await_free(const std::string& path) {
    dsd_file_lock* lock = nullptr;
    const uint64_t limit_ns = dsd_time_monotonic_ns() + uint64_t{DSD_TEST_TURN_LIMIT_MS} * 1000000U;
    CHECK(dsd_file_lock_take(path.c_str(), 0, limit_ns, &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
}

/* ---- What counts ---- */

int
case_counted() {
    begin();
    share();
    const std::string own = std::string("TEMP_20260921_010203_") + []() {
        char token[DSD_WAV_TEMP_TOKEN_TEXT_SIZE];
        CHECK(dsd_wav_temp_token_text(token, sizeof token) == 0);
        return std::string(token);
    }() + "_7";
    make("A");
    make_dir(at("A/sub"));
    for (const char* const file : {"plain", "sub/inner", "twice", "again", "late", "torn", "v2", "other-type", "no-id",
                                   "Zo\xC3\xAB \xF0\x9F\x93\xBB", "unnamed.wav", "plain.json", "blank", "start"}) {
        put_file(at("A/") + file, 1000, kNow - 9000);
    }
    put_file(at("outside"), 1000, kNow - 9000);
    for (const std::string& temp :
         {std::string(kOldTemp), std::string("TEMP_20260921_010203_00000000000000AA_12"), own, own + "8.wav",
          std::string("TEMP_20260921_010203_00000000000000AA_.wav"),
          std::string("TEMP_20260921_010203_00000000000000aa_5"), std::string("TEMP_2026092_010203_00000000000000AA_1"),
          std::string("TEMP_20260921_010203_00000000000000AA_1.mp3"),
          std::string("TEMP_20260921_010203_00000000000000AA_1_2"),
          std::string("temp_20260921_010203_00000000000000AA_6")}) {
        put_file(at("A/") + temp, 1000, kNow - 9000);
    }
    journal("A", line_of("1", "plain", 1) + "not json\n" + line_of("2", "sub/inner", 1) + "\n"
                     + line_of("3", "never-there", 1) + line_of("4", "twice", 1) + line_of("4", "again", 1)
                     + line_of("22", "again", 2) + line_of("5", "../outside", 1) + line_of("6", "./start", 1)
                     + line_of("7", "sub//inner", 1) + line_of("8", at("outside"), 1) + line_of("9", "sub\\\\inner", 1)
                     + line_of("10", "C:start", 1) + line_of("11", "", 1) + line_of("12", "sub", 1)
                     + line_of("13", "start\\u0000", 1) + line_of("14", "start\\ud83d", 1) + line_of("15", own, 1)
                     + R"({"v":2,"type":"publish","id":"16","file":"v2","start":1})" + "\n"
                     + R"({"v":1,"type":"discard","id":"17","file":"other-type","start":1})" + "\n"
                     + R"({"v":1.0,"type":"publish","id":null,"file":"no-id","start":"x"})" + "\n"
                     + R"({"v":1,"type":"publish","id":"18","file":7})" + "\n" + std::string(std::size_t{3} << 20, 'x')
                     + "\n" + line_of("19", "Zo\xC3\xAB \\ud83d\\udcfb", 1) + line_of("20", "late", 1)
                     + R"({"v":1,"type":"publish","id":"21","file":"torn","start":1})");
    /* Folders that are nobody's. */
    int number = 0;
    for (const char* const json : {"", "{", "[]", "{}", R"({"uid":7})", R"({"uid":""})", R"({"uid":"u","x":1e999})"}) {
        const std::string folder = "nobody " + std::to_string(++number);
        make_dir(at(folder));
        if (*json != '\0') {
            put_text(at(folder) + "/folder.json", json);
        }
        put_file(at(folder) + "/x", 1000, 1);
        journal(folder, line_of("n" + std::to_string(number), "x", 1));
    }
    make_dir(at("nobody 8"));
    make_dir(at("nobody 8/folder.json"));
    put_file(at("nobody 8/x"), 1000, 1);
    journal("nobody 8", line_of("n8", "x", 1));
    make("nobody 9");
    put_text(at("nobody 9/folder.json"), std::string(70000, ' '), "ab");
    put_file(at("nobody 9/x"), 1000, 1);
    journal("nobody 9", line_of("n9", "x", 1));
    make("no journal");
    put_file(at("no journal/x"), 1000, 1);

    /* Nine count: eight that may go, and one of the two that this program has unfinished, which its journal names. */
    tidy(9000, DSD_APP_TIDY_DONE, 0);
    tidy(8999, DSD_APP_TIDY_DONE, 1);
    tidy(1, DSD_APP_TIDY_DONE, 7);
    CHECK(left("A/sub").empty() && is_there(at("A/sub"))); /* an empty folder stays */
    Names stay = {own,
                  own + "8.wav",
                  "TEMP_20260921_010203_00000000000000AA_.wav",
                  "TEMP_20260921_010203_00000000000000aa_5",
                  "TEMP_2026092_010203_00000000000000AA_1",
                  "TEMP_20260921_010203_00000000000000AA_1.mp3",
                  "TEMP_20260921_010203_00000000000000AA_1_2",
                  "temp_20260921_010203_00000000000000AA_6",
                  "twice",
                  "torn",
                  "v2",
                  "other-type",
                  "unnamed.wav",
                  "plain.json",
                  "blank",
                  "start"};
    CHECK(left("A") == joined(&stay));
    CHECK(is_there(at("outside")) && is_there(at("A/recordings.jsonl")));
    for (int i = 1; i <= 9; ++i) {
        CHECK(left("nobody " + std::to_string(i)) == "x");
    }
    CHECK(left("no journal") == "x");
    return 0;
}

/* A folder with its journal was copied: each recording counts once. */
int
case_copied() {
    begin();
    share();
    make("A");
    make("B");
    for (const char* const folder : {"A", "B"}) {
        put_file(at(folder) + "/1", 1000, 1);
        put_file(at(folder) + "/2", 1000, 1);
        journal(folder, line_of("x-1", "1", 1) + line_of("x-2", "2", 2));
    }
    tidy(2000, DSD_APP_TIDY_DONE, 0);
    tidy(1999, DSD_APP_TIDY_DONE, 1);
    CHECK(left("A") == "1 2" && left("B") == "2");
    return 0;
}

int
case_order() {
    begin();
    share();
    make("A");
    make("A 2");
    make("\xF0\x9F\x93\xBB");
    make("\xEF\xBC\xA1");
    record("A", "b", 100);
    record("A", "a", 100);
    record("A 2", "z", 100);
    record("\xF0\x9F\x93\xBB", "1", 100);
    record("\xEF\xBC\xA1", "2", 100);
    record("A", "old", 101);
    record("A 2", "new", 99);
    /* Of one second: "A 2/", "A/", then the two others by their bytes. */
    const auto all = []() {
        return left("A") + "|" + left("A 2") + "|" + left("\xEF\xBC\xA1") + "|" + left("\xF0\x9F\x93\xBB");
    };
    tidy(7000, DSD_APP_TIDY_DONE, 0);
    tidy(6999, DSD_APP_TIDY_DONE, 1);
    CHECK(all() == "a b|new z|2|1");
    tidy(5999, DSD_APP_TIDY_DONE, 1);
    CHECK(all() == "a b|new|2|1");
    tidy(4000, DSD_APP_TIDY_DONE, 2); /* down to 95% */
    CHECK(all() == "|new|2|1");
    tidy(2999, DSD_APP_TIDY_DONE, 1);
    CHECK(all() == "|new||1");
    tidy(0, DSD_APP_TIDY_DONE, 0);
    tidy(-1, DSD_APP_TIDY_DONE, 0);
    tidy(INT64_MAX, DSD_APP_TIDY_DONE, 0);
    CHECK(all() == "|new||1");
    return 0;
}

/* ---- What stays ---- */

int
case_kept() {
    begin();
    share();
    const std::string elsewhere = std::string(host_dir()) + "/elsewhere";
    make_dir(elsewhere);
    const std::string link = elsewhere + "/link";
    const bool linked = host_link(at("A/1").c_str(), link.c_str(), 0) != 0;
    const std::string hard = elsewhere + "/hard";
    const Names forms = {at("A/1"), root() + "/../Call recordings/A/./1", linked ? link : at("A/1"), hard};
    for (const std::string& form : forms) {
        for (const bool by_system : {true, false}) {
            start_empty();
            make("A");
            record_five("A");
            (void)dsd_remove_file(hard.c_str());
            if (form == hard && dsd_hard_link(at("A/1").c_str(), hard.c_str()) != 0) {
                continue; /* a file system without them */
            }
            save_systems(by_system ? system_playing(form) : "[]");
            g_played = by_system ? Names({at("A/none"), "", elsewhere}) : Names({"none", form});
            tidy(2100, DSD_APP_TIDY_DONE, 4);
            CHECK(left("A") == "1"); /* it counts: with it nothing more fits into 1,995 */
            g_played.clear();
            /* A system that was switched to a receiver keeps the path. */
            save_systems(system_playing(form, "rtl"));
            tidy(500, DSD_APP_TIDY_DONE, 1);
            CHECK(left("A").empty());
        }
    }
    start_empty();
    make("A");
    record_five("A");
    save_systems("[]");
    /* Nobody can tell which file it is: its name counts, as it is written and as it leads there. */
    tidy_host_fail_object("/1", EIO);
    for (const std::string& form : {at("A/1"), root() + "/../Call recordings/A/./1"}) {
        g_played = {form};
        tidy(4999, DSD_APP_TIDY_DONE, 1);
        CHECK(is_there(at("A/1")));
        record("A", "6", 7000);
    }
    tidy_host_fail_object(nullptr, 0);
    start_empty();
    make("A");
    record_five("A");
    /* More than the limit stays: the others keep it by themselves. */
    g_played = {at("A/1"), at("A/2"), at("A/3")};
    tidy(2100, DSD_APP_TIDY_DONE, 0);
    tidy(1999, DSD_APP_TIDY_DONE, 1);
    CHECK(left("A") == "1 2 3 5");
    return 0;
}

/* Nothing goes while nobody can tell what plays. */
int
case_not_told() {
    begin();
    make("A");
    record_five("A");
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0); /* not shared: there is no library to ask */
    share();
    g_can_tell = false;
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    tidy(5000, DSD_APP_TIDY_DONE, 0); /* nobody has to be asked */
    g_can_tell = true;
    for (const char* const json : {"", "{}", "[5]", "[{\"uid\":"}) {
        save_systems(json);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    }
    const std::string mark = config() + "/library/mark";
    save_systems("[]");
    put_text(mark, "x");
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(dsd_remove_file(mark.c_str()) == 0);
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    put_text(mark, "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
    CHECK(left("A") == "1 2 3 4 5");
    CHECK(dsd_remove_file((config() + "/library/saved_systems.json").c_str()) == 0); /* there are none */
    tidy(3999, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "3 4 5");
    return 0;
}

/* What stays is asked for again before each removal. */
int
case_asked_again() {
    begin();
    share();
    for (const bool by_system : {true, false}) {
        start_empty();
        save_systems("[]");
        g_played.clear();
        make("A");
        record_five("A");
        /* 1: the count; 2: before the first goes; 3: before the second, which plays by then. */
        g_when_asked = [by_system]() {
            if (g_asked == 2 && by_system) {
                save_systems(system_playing(at("A/2")));
            } else if (g_asked == 3 && !by_system) {
                g_played = {at("A/2")};
            }
        };
        tidy(3000, DSD_APP_TIDY_DONE, 3);
        CHECK(left("A") == "2 5");
    }
    /* It has become more than the limit by itself: the others are within it, and none of them goes any more. */
    start_empty();
    save_systems("[]");
    g_played.clear();
    make("A");
    record_five("A");
    g_when_asked = []() {
        if (g_asked == 3) {
            g_played = {at("A/2"), at("A/3"), at("A/4")};
        }
    };
    tidy(2100, DSD_APP_TIDY_DONE, 1);
    CHECK(left("A") == "2 3 4 5");
    /* Nobody can tell any more. */
    g_when_asked = []() { g_can_tell = g_asked < 3; };
    g_played.clear();
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 1);
    CHECK(left("A") == "3 4 5");
    g_can_tell = true;
    /* It changes faster than it can be counted: that ends, and the next pass goes on. */
    g_when_asked = []() { g_played = {std::to_string(g_asked)}; };
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(left("A") == "3 4 5" && g_asked < 200);
    g_when_asked = nullptr;
    g_played.clear();
    tidy(1000, DSD_APP_TIDY_DONE, 3);
    return 0;
}

int
case_uploads() {
    begin();
    share();
    make("A");
    record_five("A");
    put_file(at("A/") + kOldTemp, 1000, kNow - 90000);
    g_uploads = [](const std::string& path) { return path == at("A/1") || path == at("A/") + kOldTemp; };
    tidy(3300, DSD_APP_TIDY_DONE, 3); /* these two count, and "5" is all that fits beside them */
    CHECK(left("A") == std::string("1 5 ") + kOldTemp);
    tidy(2100, DSD_APP_TIDY_HELD_BACK, 0); /* they are over the limit; the last is within it */
    g_uploads = nullptr;
    tidy(2100, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "5");
    return 0;
}

/* ---- What cannot be read ---- */

int
case_unreadable() {
    begin();
    share();
    make("A");
    make("B");
    record_five("A");
    record("B", "x", 90000);
    dsd_neo_log_set_tap(keep_log, nullptr);
    for (const char* const file : {"B/recordings.jsonl", "B/folder.json"}) {
        g_log.clear();
        tidy_host_fail_open(file, EACCES);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        tidy(100000, DSD_APP_TIDY_HELD_BACK, 0); /* nobody can tell how much there is */
        CHECK(times_logged(at(file)) == 1);
        tidy_host_fail_open(nullptr, 0);
        tidy(100000, DSD_APP_TIDY_DONE, 0);
        tidy_host_fail_open(file, EIO);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        CHECK(times_logged(at(file)) == 2); /* it could be read in between */
        tidy_host_fail_open(nullptr, 0);
    }
    /* Something else is at the journal's name. */
    CHECK(dsd_remove_file((at("B") + "/recordings.jsonl").c_str()) == 0);
    make_dir(at("B/recordings.jsonl"));
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(left("A") == "1 2 3 4 5" && left("B") == "x");
    CHECK(dsd_rmdir((at("B") + "/recordings.jsonl").c_str()) == 0);
    tidy(3999, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "3 4 5" && left("B") == "x"); /* no journal names it any more */
    return 0;
}

/* ---- Files that change under it ---- */

/* Right before the last looks at the first that is to go. */
bool g_changed = false;

void
change_first(const std::function<void()>& change) {
    g_changed = false;
    g_uploads = [change](const std::string& path) {
        if (!g_changed && path == at("A/1")) {
            g_changed = true;
            change();
        }
        return false;
    };
}

int
case_changed() {
    begin();
    share();
    const auto again = [](const std::function<void()>& change, const std::string& expected) {
        start_empty();
        make("A");
        record_five("A");
        change_first(change);
        const Pass pass(4200);
        CHECK(g_changed && pass.answer == DSD_APP_TIDY_DONE);
        if (left("A") != expected) {
            DSD_FPRINTF(stderr, "\"%s\" is left, not \"%s\"\n", left("A").c_str(), expected.c_str());
        }
        CHECK(left("A") == expected);
    };
    /* Somebody works on it: it stays, counts as it is now, and the next go. */
    again([]() { put_file(at("A/1"), 1000, kNow); }, "1 4 5");
    again([]() { put_text(at("A/1"), "more", "ab"); }, "1 4 5");
    /* Removed by hand, and others with it: what is left is within the limit. */
    again([]() { CHECK(dsd_remove_file(at("A/1").c_str()) == 0); }, "2 3 4 5");
    again(
        []() {
            CHECK(dsd_remove_file(at("A/1").c_str()) == 0);
            CHECK(dsd_remove_file(at("A/4").c_str()) == 0);
        },
        "2 3 5");
    /* It is a folder by now, which is not looked into. */
    again(
        []() {
            CHECK(dsd_remove_file(at("A/1").c_str()) == 0);
            make_dir(at("A/1"));
            put_text(at("A/1/x"), "x");
        },
        "2 3 4 5");
    CHECK(is_there(at("A/1/x")));
    /* The folder is the user's own now. */
    again(
        []() {
            CHECK(dsd_remove_file((at("A") + "/folder.json").c_str()) == 0 && dsd_remove_file(at("A/1").c_str()) == 0);
        },
        "2 3 4 5");
    return 0;
}

/* What was counted does not hold for ever: what the user removes by hand meanwhile is seen. */
int
case_stale() {
    begin();
    share();
    make("A");
    record_five("A");
    /* 5,000 are over the limit, and with 3,000 there is nothing to do. */
    g_stop = []() {
        if (g_asked == 1) {
            g_stop = nullptr;
            CHECK(dsd_remove_file(at("A/3").c_str()) == 0 && dsd_remove_file(at("A/4").c_str()) == 0);
            tidy_host_later(3600);
        }
        return false;
    };
    tidy(4200, DSD_APP_TIDY_DONE, 0);
    CHECK(left("A") == "1 2 5");
    return 0;
}

int
case_refused() {
    begin();
    share();
    make("A");
    record_five("A");
    dsd_neo_log_set_tap(keep_log, nullptr);
    tidy_host_fail_remove("/1", EACCES);
    tidy(4000, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "1 4 5" && times_logged(at("A/1")) == 1);
    tidy(2100, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "1" && times_logged(at("A/1")) == 1);
    tidy(500, DSD_APP_TIDY_HELD_BACK, 0);
    tidy_host_fail_remove(nullptr, 0);
    tidy(500, DSD_APP_TIDY_DONE, 1);
    return 0;
}

/* ---- Two programs ---- */

/* It holds the lock from "holds" to "let-go", as the window does. */
int
part_hold_lock() {
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_OK);
    set_mark("holds");
    await_mark("let-go");
    dsd_file_lock_release(lock);
    set_mark("free");
    await_mark("end");
    return 0;
}

int
case_other_tidies() {
    begin();
    make("A");
    record_five("A");
    dsd_test_process* const second = start_second("hold-lock");
    share();
    await_mark("holds");
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_BUSY && lock == nullptr);
    tidy(1000, DSD_APP_TIDY_SKIPPED, 0);
    CHECK(left("A") == "1 2 3 4 5");
    set_mark("let-go");
    await_mark("free");
    tidy(3999, DSD_APP_TIDY_DONE, 2); /* given back at once, by the program that goes on */
    /* This program, as the window, for as long as it wants, against its own passes too. */
    CHECK(dsd_app_recording_tidy_lock((root() + "/").c_str(), &lock) == DSD_FILE_LOCK_OK);
    tidy(1000, DSD_APP_TIDY_SKIPPED, 0);
    dsd_file_lock_release(lock);
    set_mark("end");
    CHECK(dsd_test_process_wait(second) == 0);
    tidy(1000, DSD_APP_TIDY_DONE, 3);
    CHECK(is_there(at("tidy.lock")) && left("A").empty());
    return 0;
}

/* Another program's session: it holds a folder while it records, and still uploads. */
int
part_record() {
    await_mark("begin");
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &hold) == DSD_APP_RECORDING_LOCKED);
    if (g_word == "published") {
        record("B", "new", 10);
    }
    set_mark("records");
    await_mark("let-go");
    dsd_app_recording_hold_release(&hold);
    set_mark("free");
    await_mark("end");
    return 0;
}

int
case_other_records() {
    begin();
    make("A");
    make("B");
    dsd_test_process* const second = start_second("record");
    share();
    /* B: two old ones, one that is an hour old to the second, one that is not yet, and one from a clock that is ahead.
       */
    record("B", "old1", 9000);
    record("B", "old2", 8000);
    record("B", "hour", 3600);
    record("B", "young", 3599);
    record("B", "ahead", -500);
    put_file(at("B/") + kOldTemp, 1000, kNow - 90000);
    record("A", "young", 3700);
    record("A", "newest", 10);
    set_mark("begin");
    await_mark("records");
    CHECK(dsd_app_recording_folder_held_here(at("B").c_str()) == 0);
    /* The unfinished one does not count, so these are 7,000. */
    tidy(7000, DSD_APP_TIDY_DONE, 0);
    tidy(6999, DSD_APP_TIDY_DONE, 1);
    CHECK(left("B") == std::string(kOldTemp) + " ahead hour old2 young");
    tidy(1, DSD_APP_TIDY_DONE, 4); /* what stays is over the limit by itself: the others keep it on their own */
    CHECK(left("A").empty() && left("B") == std::string(kOldTemp) + " ahead young");
    set_mark("let-go");
    await_mark("free");
    tidy(2999, DSD_APP_TIDY_DONE, 1); /* nobody has it: the unfinished one counts, and is the oldest */
    CHECK(left("B") == "ahead young");
    /* A session of this program has it: that is asked for each file by itself. */
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &hold) == DSD_APP_RECORDING_LOCKED);
    CHECK(dsd_app_recording_folder_held_here(at("B").c_str()) == 1);
    put_file(at("B/") + kOldTemp, 1000, kNow - 90000);
    tidy(1, DSD_APP_TIDY_DONE, 3);
    CHECK(left("B").empty());
    CHECK(dsd_app_recording_folder_held_here(at("B").c_str()) == 1); /* and it has it still */
    dsd_app_recording_hold_release(&hold);
    set_mark("end");
    CHECK(dsd_test_process_wait(second) == 0);
    return 0;
}

/* Another program takes the folder after what is unfinished in it was counted, and before it goes. */
int
case_taken_meanwhile() {
    begin();
    make("B");
    dsd_test_process* const second = start_second("record");
    share();
    put_file(at("B/") + kOldTemp, 1000, kNow - 90000);
    record("B", "old", 9000);
    record("B", "young", 10);
    g_stop = []() {
        if (g_asked == 1) {
            g_stop = nullptr;
            set_mark("begin");
            await_mark("records");
        }
        return false;
    };
    tidy(1500, DSD_APP_TIDY_DONE, 1);
    CHECK(left("B") == std::string(kOldTemp) + " young");
    set_mark("let-go");
    set_mark("end");
    CHECK(dsd_test_process_wait(second) == 0);
    return 0;
}

/* Another program takes the folder and publishes a recording into it right before its journal is read. */
int
case_published_meanwhile() {
    begin();
    make("B");
    dsd_test_process* const second = start_second("record", "published");
    share();
    record("B", "old", 9000);
    tidy_host_before_open("B/recordings.jsonl", []() {
        set_mark("begin");
        await_mark("records");
    });
    tidy(1, DSD_APP_TIDY_DONE, 1);
    CHECK(left("B") == "new");
    set_mark("let-go");
    set_mark("end");
    CHECK(dsd_test_process_wait(second) == 0);
    return 0;
}

constexpr int kMany = 60;
constexpr std::int64_t kManyLimit = std::int64_t{1000} * kMany;

void
record_many() {
    for (const char* const folder : {"A", "B"}) {
        make(folder);
        for (int i = 0; i < kMany; ++i) {
            record(folder, std::to_string(100 + i), 100000 - 10 * i - (*folder == 'B' ? 5 : 0));
        }
    }
}

/* What a limit of half of record_many() leaves, down to 95% of it: the newest of both, those of B being younger. */
constexpr int kManyLeft = kMany * 95 / 100;

void
check_many_left() {
    Names a;
    Names b;
    for (int i = 0; i < kMany; ++i) {
        if (i >= kMany - kManyLeft / 2) {
            a.push_back(std::to_string(100 + i));
        }
        if (i >= kMany - (kManyLeft + 1) / 2) {
            b.push_back(std::to_string(100 + i));
        }
    }
    CHECK(left("A") == joined(&a) && left("B") == joined(&b));
}

/* A pass that stops for good before its removal with the number in the last argument. */
int
part_stop() {
    share();
    tidy_host_now(kNow);
    g_uploads = [](const std::string& /*path*/) {
        static int number = 0;
        if (std::to_string(++number) == g_word) {
            set_mark("stopped");
            (void)dsd_test_mark_await(host_dir(), "never");
        }
        return false;
    };
    return Pass(kManyLimit).answer;
}

int
case_killed() {
    begin();
    record_many();
    dsd_test_process* const second = start_second("stop", "20");
    share();
    await_mark("stopped");
    tidy(kManyLimit, DSD_APP_TIDY_SKIPPED, 0);
    CHECK(dsd_test_process_kill(second) == 0);
    await_free(at("tidy.lock"));
    tidy(kManyLimit, DSD_APP_TIDY_DONE, 2 * kMany - 19 - kManyLeft); /* 19 went before */
    check_many_left();
    return 0;
}

/* Passes of two programs at once: together they remove what one would. */
int
part_at_once() {
    share();
    tidy_host_now(kNow);
    set_mark("ready");
    CHECK(dsd_test_mark_await(host_dir(), "go") == 0);
    std::size_t removed = 0;
    for (int round = 0; round < 50; ++round) {
        const Pass pass(kManyLimit);
        CHECK(pass.answer == DSD_APP_TIDY_DONE || pass.answer == DSD_APP_TIDY_SKIPPED);
        removed += pass.removed;
    }
    put_text(std::string(host_dir()) + "/told", std::to_string(removed));
    return 0;
}

int
case_at_once() {
    begin();
    record_many();
    dsd_test_process* const second = start_second("at-once");
    share();
    await_mark("ready");
    set_mark("go");
    std::size_t removed = 0;
    for (int round = 0; round < 50; ++round) {
        const Pass pass(kManyLimit);
        CHECK(pass.answer == DSD_APP_TIDY_DONE || pass.answer == DSD_APP_TIDY_SKIPPED);
        removed += pass.removed;
    }
    CHECK(dsd_test_process_wait(second) == 0);
    const std::string path = std::string(host_dir()) + "/told";
    std::FILE* const fp = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    char told[32] = "";
    CHECK(fp != nullptr && std::fgets(told, sizeof told, fp) != nullptr && std::fclose(fp) == 0);
    char* end = nullptr;
    removed += std::strtoul(told, &end, 10);
    CHECK(end != told && *end == '\0' && removed == 2 * kMany - kManyLeft);
    check_many_left();
    return 0;
}

int
case_no_locks() {
    begin();
    share();
    make("A");
    record_five("A");
    put_file(at("A/") + kOldTemp, 1000, kNow - 90000);
    dsd_file_lock* lock = nullptr;
    host_fail_locks(ENOTSUP);
    tidy(1000, DSD_APP_TIDY_NO_LOCKS, 0);
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_UNSUPPORTED && lock == nullptr);
    host_fail_locks(EIO);
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_FAILED && errno == EIO);
    /* Only the folder has none: it can be another program's. */
    host_fail_locks(0);
    for (const int error : {ENOTSUP, EACCES}) {
        static int fails;
        fails = error;
        host_before_lock([]() { host_before_lock([]() { host_fail_locks(fails); }); });
        record("A", "young" + std::to_string(error), 10);
        tidy(1, DSD_APP_TIDY_DONE, error == ENOTSUP ? 5 : 0);
        host_fail_locks(0);
    }
    Names stay = {kOldTemp, "young" + std::to_string(ENOTSUP), "young" + std::to_string(EACCES)};
    CHECK(left("A") == joined(&stay));
    return 0;
}

/* ---- Stop, clock, places ---- */

int
case_stop() {
    begin();
    share();
    make("A");
    record_five("A");
    static int asked;
    static int stops_at;
    g_stop = []() { return ++asked == stops_at; };
    std::size_t removed = 0;
    int stopped = 0;
    for (stops_at = 1;; ++stops_at) {
        asked = 0;
        const Pass pass(1000);
        removed += pass.removed;
        if (pass.answer == DSD_APP_TIDY_DONE) {
            break;
        }
        CHECK(pass.answer == DSD_APP_TIDY_STOPPED && asked == stops_at); /* not asked again, so nothing more went */
        stopped++;
    }
    CHECK(stopped >= 3 && removed == 5 && left("A").empty());
    /* In the middle of a long journal, and of many files. */
    make("B");
    std::string lines;
    for (int i = 0; i < 1000; ++i) {
        lines += line_of("b" + std::to_string(i), "none" + std::to_string(i), 1);
    }
    journal("B", lines);
    stops_at = 0;
    asked = 0;
    tidy(1000, DSD_APP_TIDY_DONE, 0);
    CHECK(asked >= 2 + 1000 / 64);
    return 0;
}

/* The time of day counts only for how old a recording in another program's folder is. */
int
case_clock() {
    begin();
    share();
    for (const std::int64_t now : {std::int64_t{1}, kNow - 100000000, kNow + 100000000}) {
        start_empty();
        make("A");
        record_five("A");
        put_file(at("A/") + kOldTemp, 1000, 1);
        tidy_host_now(now);
        tidy(3000, DSD_APP_TIDY_DONE, 4);
        CHECK(left("A") == "4 5");
        dsd_file_lock* other = nullptr; /* whose, nobody can see */
        CHECK(dsd_file_lock_take((at("A") + "/recordings.lock").c_str(), 0, 0, &other) == DSD_FILE_LOCK_OK);
        tidy(1, DSD_APP_TIDY_DONE, now > kNow ? 2 : 0);
        dsd_file_lock_release(other);
    }
    return 0;
}

int
case_links() {
    begin();
    share();
    const std::string elsewhere = std::string(host_dir()) + "/elsewhere";
    const std::string link = std::string(host_dir()) + "/link";
    if (!host_link(root().c_str(), link.c_str(), 1)) {
        return host_not_checked("links: there can be none here");
    }
    make("A");
    make_dir(elsewhere);
    make_dir(elsewhere + "/deep");
    make_dir(at("A/real"));
    for (const std::string& file : {elsewhere + "/x", elsewhere + "/deep/x", at("A/x"), at("A/real/x")}) {
        put_file(file, 1000, kNow - 9000);
    }
    /* A recording, a folder on the way to one, and the owner's folder. */
    CHECK(host_link((elsewhere + "/x").c_str(), at("A/linked").c_str(), 0) == 1);
    CHECK(host_link((elsewhere + "/x").c_str(), (at("A/") + kOldTemp).c_str(), 0) == 1);
    CHECK(host_link((elsewhere + "/deep").c_str(), at("A/deep").c_str(), 1) == 1);
    CHECK(host_link(at("A").c_str(), at("B").c_str(), 1) == 1);
    journal("A",
            line_of("1", "linked", 1) + line_of("2", "deep/x", 1) + line_of("3", "x", 1) + line_of("4", "real/x", 2));
    tidy(2000, DSD_APP_TIDY_DONE, 0);
    tidy(1999, DSD_APP_TIDY_DONE, 1);
    CHECK(!is_there(at("A/x")) && is_there(at("A/real/x")));
    /* The user may have the whole root elsewhere. */
    save_systems(system_playing(link + "/A/real/x"));
    CHECK(Pass(1, link).answer == DSD_APP_TIDY_DONE && is_there(at("A/real/x")));
    save_systems("[]");
    const Pass through(1, link);
    CHECK(through.answer == DSD_APP_TIDY_DONE && through.removed == 1 && !is_there(at("A/real/x")));
    CHECK(is_there(elsewhere + "/x") && is_there(elsewhere + "/deep/x") && is_there(at("A/linked")));
    /* A link takes a place right before the removal: of the file, of a folder on the way, of the owner's folder. */
    for (const char* const place : {"A/1", "A/real", "A"}) {
        static std::string from;
        static std::string to;
        static bool swapped;
        start_empty();
        make("A");
        make_dir(at("A/real"));
        record("A", "1", 9000);
        record("A", "real/2", 9500);
        from = at(place);
        to = elsewhere + (std::strcmp(place, "A") == 0 ? "/deep" : "/x");
        const bool folder = std::strcmp(place, "A/1") != 0;
        if (folder) { /* what lies there has the same names, sizes and times */
            host_remove((elsewhere + "/deep").c_str());
            make_dir(elsewhere + "/deep");
            make_dir(elsewhere + "/deep/real");
            for (const char* const same : {"/deep/1", "/deep/2", "/deep/real/2"}) {
                put_file(elsewhere + same, 1000, kNow - (std::strcmp(same, "/deep/1") == 0 ? 9000 : 9500));
            }
            to = elsewhere + "/deep";
        }
        swapped = false;
        g_uploads = [folder](const std::string& path) {
            if (!swapped && (folder || path == from)) {
                swapped = std::rename(from.c_str(), (std::string(host_dir()) + "/moved").c_str()) == 0;
                CHECK(!swapped || host_link(to.c_str(), from.c_str(), folder ? 1 : 0) == 1);
            }
            return false;
        };
        CHECK(Pass(1).answer == DSD_APP_TIDY_DONE);
        CHECK(swapped || DSD_PLATFORM_WIN_NATIVE); /* which moves no folder with an open file in it */
        CHECK(is_there(elsewhere + "/x"));
        CHECK(!folder
              || (is_there(elsewhere + "/deep/1") && is_there(elsewhere + "/deep/2")
                  && is_there(elsewhere + "/deep/real/2")));
        host_remove((std::string(host_dir()) + "/moved").c_str());
    }
    g_uploads = nullptr;
    /* A journal that is a link is none that can be read. */
    start_empty();
    make("A");
    put_text(elsewhere + "/journal", "");
    CHECK(host_link((elsewhere + "/journal").c_str(), (at("A") + "/recordings.jsonl").c_str(), 0) == 1);
    tidy(1, DSD_APP_TIDY_HELD_BACK, 0);
    /* So is no lock file taken through one. */
    host_remove(at("tidy.lock").c_str());
    CHECK(host_link((elsewhere + "/none").c_str(), at("tidy.lock").c_str(), 0) == 1);
    tidy(1, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(!is_there(elsewhere + "/none"));
    return 0;
}

/* The root, or the drive it is on, goes away, and maybe another folder is at its place. */
int
case_root_gone() {
    begin();
    share();
    static bool another;
    static bool gone;
    static int when;
    const std::string moved = std::string(host_dir()) + "/moved";
    for (when = 0; when < 3; ++when) {
        for (const bool one_comes : {false, true}) {
            another = one_comes;
            start_empty();
            make("A");
            make("B");
            record_five("A");
            record("B", "1", 10);
            const auto go = []() {
                gone = std::rename(root().c_str(), (std::string(host_dir()) + "/moved").c_str()) == 0;
                if (gone && another) { /* with files of the same names, sizes and times */
                    make_dir(root());
                    make("A");
                    record_five("A");
                }
            };
            gone = false;
            g_stop = [go]() { /* at the start, while it counts, before a removal */
                              static int asked = 0;
                              asked++;
                              if (when < 2 ? asked == (when == 0 ? 1 : 3) : g_asked == 2) {
                                  g_stop = nullptr;
                                  asked = 0;
                                  go();
                              }
                              return false;
            };
            const Pass pass(1000);
            g_stop = nullptr;
            if (!gone) { /* Windows moves no folder with an open file in it */
                CHECK(DSD_PLATFORM_WIN_NATIVE && pass.answer == DSD_APP_TIDY_DONE);
                continue;
            }
            CHECK(pass.answer == DSD_APP_TIDY_HELD_BACK && pass.removed == (when == 2 ? 1U : 0U));
            CHECK(is_there(root()) == another && (!another || left("A") == "1 2 3 4 5"));
            host_remove(moved.c_str());
        }
    }
    /* Nothing is there, and nothing is made. */
    host_remove(root().c_str());
    dsd_file_lock* lock = nullptr;
    tidy(1, DSD_APP_TIDY_DONE, 0);
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_FAILED && errno == ENOENT);
    CHECK(!is_there(root()));
    put_text(root(), "");
    tidy(1, DSD_APP_TIDY_HELD_BACK, 0);
    return 0;
}

int
case_names() {
    begin();
    share();
    /* As deep as it goes: one place counts, the next one does not. macOS has no longer path, counted with the file. */
    const std::size_t most = 1000;
    const std::string folder = "\xE4\xB8\xAD\xD0\x96 \"a\" & Zo\xC3\xAB (0a0b0c0d) 2";
#if DSD_PLATFORM_WIN_NATIVE
    const std::string name = "Zo\xC3\xAB";
#else
    const std::string& name = folder;
#endif
    make(name);
    std::string path;
    while (at(name).size() + path.size() + 60 < most) {
        path += (path.empty() ? "" : "/") + std::string(50, 'd');
        make_dir(at(name) + "/" + path);
    }
    path += "/" + std::string(most - at(name).size() - path.size() - 2, 'f');
    record(name, path, 9000);
    record(name, "\xF0\x9F\x93\xBB 1.wav", 8000);
    record(name, "b", 7000);
    CHECK(at(name + "/" + path).size() == most);
    save_systems(system_playing(at(name) + "/\xF0\x9F\x93\xBB 1.wav"));
    tidy(2999, DSD_APP_TIDY_DONE, 1);
    CHECK(!is_there(at(name + "/" + path)));
    tidy(1500, DSD_APP_TIDY_DONE, 1);
    CHECK(left(name) == "\xF0\x9F\x93\xBB 1.wav");
#if defined(__linux__)
    /* The window sees no name that is no UTF-8. */
    save_systems("[]");
    make("A \xFF");
    record("A \xFF", "1", 9000);
    tidy(1, DSD_APP_TIDY_DONE, 1);
    CHECK(left("A \xFF") == "1" && left(name).empty());
#endif
    return 0;
}

int
case_arguments() {
    begin();
    share();
    make("A");
    record_five("A");
    dsd_file_lock* lock = nullptr;
    std::size_t removed = 7;
    CHECK(dsd_app_recording_tidy(nullptr, &removed) == DSD_APP_TIDY_HELD_BACK && errno == EINVAL && removed == 0);
    dsd_app_tidy_request request = {};
    request.limit = 1000;
    CHECK(dsd_app_recording_tidy(&request, nullptr) == DSD_APP_TIDY_HELD_BACK && errno == EINVAL);
    request.root = "";
    CHECK(dsd_app_recording_tidy(&request, nullptr) == DSD_APP_TIDY_HELD_BACK && errno == EINVAL);
    CHECK(dsd_app_recording_tidy_lock(nullptr, &lock) == DSD_FILE_LOCK_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_tidy_lock("", &lock) == DSD_FILE_LOCK_FAILED && errno == EINVAL);
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), nullptr) == DSD_FILE_LOCK_FAILED && errno == EINVAL);
    CHECK(!is_there(at("tidy.lock")));
    /* Without the functions, and with a separator at the end. */
    const std::string spelled = root() + "//";
    request.root = spelled.c_str();
    save_systems(system_playing(at("A/1")));
    CHECK(dsd_app_recording_tidy(&request, nullptr) == DSD_APP_TIDY_DONE && left("A") == "1");
    return 0;
}

/* Many recordings: how long it takes is printed. "--many <folders> <in each>" has another number of them. */
int
many(int folders, int each) {
    begin();
    share();
    const uint64_t began = dsd_time_monotonic_ns();
    for (int folder = 0; folder < folders; ++folder) {
        const std::string name = "Site A (" + std::to_string(1000 + folder) + ")";
        std::string lines;
        make(name);
        for (int i = 0; i < each; ++i) {
            const std::string file = "20260921_010203_" + std::to_string(1000 + i) + "_Site A_Group.wav";
            const int age = 1000000 - (i * folders + folder);
            put_file(at(name) + "/" + file, 10, kNow - age);
            lines += line_of(std::to_string(folder) + "-" + std::to_string(i), file, kNow - age);
        }
        journal(name, lines);
    }
    const auto seconds = [](uint64_t from) { return static_cast<double>(dsd_time_monotonic_ns() - from) / 1e9; };
    DSD_FPRINTF(stderr, "%d recordings in %d folders made in %.2f s\n", folders * each, folders, seconds(began));
    const std::int64_t all = std::int64_t{10} * folders * each;
    for (const std::int64_t limit : {all, all - 1, all / 10}) {
        const uint64_t from = dsd_time_monotonic_ns();
        const Pass pass(limit);
        DSD_FPRINTF(stderr, "%zu removed in %.2f s\n", pass.removed, seconds(from));
        CHECK(pass.answer == DSD_APP_TIDY_DONE && (pass.removed > 0) == (limit != all));
    }
    return 0;
}

int
case_many() {
    return many(50, 40);
}

struct Named {
    const char* name;
    int (*run)();
};

const Named kCases[] = {
    {"counted", case_counted},
    {"copied", case_copied},
    {"order", case_order},
    {"kept", case_kept},
    {"not_told", case_not_told},
    {"asked_again", case_asked_again},
    {"uploads", case_uploads},
    {"unreadable", case_unreadable},
    {"changed", case_changed},
    {"stale", case_stale},
    {"refused", case_refused},
    {"other_tidies", case_other_tidies},
    {"other_records", case_other_records},
    {"taken_meanwhile", case_taken_meanwhile},
    {"published_meanwhile", case_published_meanwhile},
    {"killed", case_killed},
    {"at_once", case_at_once},
    {"no_locks", case_no_locks},
    {"stop", case_stop},
    {"clock", case_clock},
    {"links", case_links},
    {"root_gone", case_root_gone},
    {"names", case_names},
    {"arguments", case_arguments},
    {"many", case_many},
};

const Named kParts[] = {
    {"hold-lock", part_hold_lock},
    {"record", part_record},
    {"stop", part_stop},
    {"at-once", part_at_once},
};

/* Runs @p test in a new temporary folder. */
int
in_folder(const std::function<int()>& test) {
    host_make();
    const int rc = host_has_locks() ? test() : host_not_checked("locks: this file system has none");
    tidy_host_leave(config().c_str());
    host_remove(host_dir());
    return rc;
}

int
number_in(const char* text) {
    char* end = nullptr;
    const long value = std::strtol(text, &end, 10);
    CHECK(end != text && *end == '\0' && value > 0 && value <= 100000);
    return static_cast<int>(value);
}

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
    if (argc == 4 && std::strcmp(argv[1], "--many") == 0) {
        const int folders = number_in(argv[2]);
        const int each = number_in(argv[3]);
        return in_folder([=]() { return many(folders, each); });
    }
    for (const Named& test : kCases) {
        if (argc == 2 && std::strcmp(argv[1], test.name) == 0) {
            return in_folder(test.run);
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
