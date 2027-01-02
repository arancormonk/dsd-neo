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
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dsd-neo/app_control/recording_folder.h>
#include <dsd-neo/app_control/recording_tidy.h>
#include <dsd-neo/app_control/stored_record.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/core/wav_journal.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/posix_compat.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/log.h>
#include <functional>
#include <new>
#include <string>
#include <vector>

#include "library_files.h"
#include "library_pairing.h"
#include "recording_folder_host.h"
#include "recording_tidy_host.h"
#include "second_process.h"
#include "stored_record_checks.h"

/* Where this program can replace operator new. Not with MSVC, and not under the thread sanitizer, which with Clang
   links operators of its own into the program. */
#if defined(_MSC_VER) || defined(__SANITIZE_THREAD__)
#define REPLACES_NEW 0
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define REPLACES_NEW 0
#endif
#endif
#ifndef REPLACES_NEW
#define REPLACES_NEW 1
#endif

#if REPLACES_NEW
namespace {
std::atomic<std::size_t> g_largest{0}; /* what was asked for at one time */
} // namespace

/* Never inlined: seen from a caller, free() for what some other operator new gave would look like a mistake. */
#define REPLACED_OPERATOR __attribute__((noinline))

REPLACED_OPERATOR void*
operator new(std::size_t size) {
    if (size > g_largest) {
        g_largest = size;
    }
    void* const storage = std::malloc(size > 0 ? size : 1);
    if (storage == nullptr) {
        throw std::bad_alloc();
    }
    return storage;
}

REPLACED_OPERATOR void
operator delete(void* storage) noexcept {
    std::free(storage);
}

REPLACED_OPERATOR void
operator delete(void* storage, std::size_t /*size*/) noexcept {
    std::free(storage);
}
#endif

namespace {

using Names = std::vector<std::string>;
using Answer = dsd_app_tidy_answer;

/* When everything here happens. */
constexpr std::int64_t kNow = 1790000000;
constexpr const char* kSystem = "0a0b0c0d-0000-4000-8000-000000000001";
constexpr const char* kOldTemp = "TEMP_20260921_010203_00000000000000AA_1";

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

/* The recording @p name, which is given without its ending everywhere here. */
std::string
wav(const std::string& name) {
    return at(name) + ".wav";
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
    put_file(wav(folder + "/" + file), size, kNow - age);
    journal(folder, line_of(std::to_string(std::hash<std::string>()(folder + "/" + file)), file + ".wav", kNow - age));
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
    for (std::string& name : names) {
        if (name.size() > 4 && name.compare(name.size() - 4, 4, ".wav") == 0) {
            name.resize(name.size() - 4);
        }
    }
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
    for (const char* const store : {"saved_systems", "scan_lists", "decryption_profiles"}) {
        put_text(config() + "/library/" + store + ".json", "[]");
    }
    put_text(config() + "/library/settings.json", "{}");
    put_text(config() + "/library/mark", "0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d");
}

/* The root and a library without systems, shared by this program. A second program is started before that. */
void
begin() {
    make_dir(std::string(host_dir()) + "/data");
    make_dir(root());
    make_library();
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

std::string
data_dir() {
    return std::string(host_dir()) + "/data";
}

struct Pass {
    explicit Pass(std::int64_t limit, const std::string& in = root()) {
        dsd_app_tidy_request request = {};
        const std::string data = data_dir();
        g_asked = 0;
        request.root = in.c_str();
        request.data_dir = data.c_str();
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
    for (const char* const file : {"plain.wav",
                                   "sub/inner.WAV",
                                   "twice.wav",
                                   "again.wav",
                                   "late.wav",
                                   "torn.wav",
                                   "v2.wav",
                                   "discarded.wav",
                                   "no-id.wAv",
                                   "Zo\xC3\xAB \xF0\x9F\x93\xBB.wav",
                                   "unnamed.wav",
                                   "plain.wav.json",
                                   "wav",
                                   "start.wav",
                                   "other.mp3",
                                   "TEMP_20260921_010203_00000000000000AA_1.wav",
                                   "TEMP_20260921_010203_00000000000000AA_12",
                                   "TEMP_20260921_010203_00000000000000AA_.wav",
                                   "TEMP_20260921_010203_00000000000000aa_5",
                                   "TEMP_2026092_010203_00000000000000AA_1",
                                   "TEMP_20260921_010203_00000000000000AA_1.mp3",
                                   "TEMP_20260921_010203_00000000000000AA_1_2",
                                   "temp_20260921_010203_00000000000000AA_6"}) {
        put_file(at("A/") + file, 1000, kNow - 9000);
    }
    put_file(at("A/") + own, 1000, kNow - 9000);
    put_file(at("A/") + own + "8.wav", 1000, kNow - 9000);
    put_file(wav("outside"), 1000, kNow - 9000);
    std::string lines;
    int id = 0;
    for (const std::string& file :
         {std::string("plain.wav"), std::string("sub/inner.WAV"), std::string("never-there.wav"),
          std::string("Zo\xC3\xAB \\ud83d\\udcfb.wav"), std::string("late.wav"), std::string("again.wav"),
          /* Not in the folder, no file, or not named as a recording is: */
          std::string("../outside.wav"), std::string("./start.wav"), std::string("sub//inner.WAV"), wav("outside"),
          std::string("sub\\\\inner.WAV"), std::string("C:start.wav"), std::string("sub"), std::string(),
          std::string("start.wav\\u0000"), std::string("start\\ud83d.wav"), std::string("wav"), std::string(".wav"),
          std::string("other.mp3"), own + "8.wav", std::string("recordings.jsonl"), std::string("folder.json"),
          std::string("recordings.lock"), std::string("folder.json\\u0000.wav")}) {
        id++;
        lines += line_of(std::to_string(id), file, 1) + (id % 4 == 0 ? "not json\n\n" : "");
    }
    /* The last line of an id counts, however long it is. */
    lines += line_of("a", "twice.wav", 1);
    lines += std::string(std::size_t{3} << 20, ' ') + line_of("a", "again.wav", 2);
    lines += R"({"v":2,"type":"publish","id":"b","file":"v2.wav","start":1})"
             "\n";
    lines += R"({"v":1,"type":"discard","id":"c","file":"discarded.wav","start":1})"
             "\n";
    lines += R"({"v":1.0,"type":"publish","id":null,"file":"no-id.wAv","start":"x"})"
             "\n";
    lines += R"({"v":1,"type":"publish","id":"d","file":7})"
             "\n";
    lines += R"({"v":1,"type":"publish","id":"e","file":"torn.wav","start":1})";
    journal("A", lines);
    /* Folders that are nobody's. */
    int number = 0;
    for (const char* const json : {"", "{", "[]", "{}", R"({"uid":7})", R"({"uid":""})", R"({"uid":"u","x":1e999})"}) {
        const std::string folder = "nobody " + std::to_string(++number);
        make_dir(at(folder));
        if (*json != '\0') {
            put_text(at(folder) + "/folder.json", json);
        }
        record(folder, "x", 9000);
    }
    make_dir(at("nobody 8"));
    make_dir(at("nobody 8/folder.json"));
    record("nobody 8", "x", 9000);
    make("nobody 9");
    put_text(at("nobody 9/folder.json"), std::string(70000, ' '), "ab");
    record("nobody 9", "x", 9000);
    make("no journal");
    put_file(wav("no journal/x"), 1000, 1);

    tidy(8000, DSD_APP_TIDY_DONE, 0);
    tidy(7999, DSD_APP_TIDY_DONE, 1);
    tidy(1, DSD_APP_TIDY_DONE, 7);
    CHECK(left("A/sub").empty() && is_there(at("A/sub"))); /* an empty folder stays */
    Names stay = {own,
                  own + "8",
                  "TEMP_20260921_010203_00000000000000AA_",
                  "TEMP_20260921_010203_00000000000000aa_5",
                  "TEMP_2026092_010203_00000000000000AA_1",
                  "TEMP_20260921_010203_00000000000000AA_1.mp3",
                  "TEMP_20260921_010203_00000000000000AA_1_2",
                  "temp_20260921_010203_00000000000000AA_6",
                  "twice",
                  "torn",
                  "v2",
                  "discarded",
                  "unnamed",
                  "plain.wav.json",
                  "wav",
                  "start",
                  "other.mp3"};
    CHECK(left("A") == joined(&stay));
    CHECK(is_there(wav("outside")) && is_there(at("A/recordings.jsonl")) && is_there(at("A/recordings.lock")));
    CHECK(is_there(at("A") + "/folder.json"));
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
        put_file(wav(std::string(folder) + "/1"), 1000, 1);
        put_file(wav(std::string(folder) + "/2"), 1000, 1);
        journal(folder, line_of("x-1", "1.wav", 1) + line_of("x-2", "2.wav", 2));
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
    const bool linked = host_link(wav("A/1").c_str(), link.c_str(), 0) != 0;
    const std::string hard = elsewhere + "/hard";
    const Names forms = {wav("A/1"), root() + "/../Call recordings/A/./1.wav", linked ? link : wav("A/1"), hard};
    for (const std::string& form : forms) {
        for (const bool by_system : {true, false}) {
            start_empty();
            make("A");
            record_five("A");
            (void)dsd_remove_file(hard.c_str());
            if (form == hard && dsd_hard_link(wav("A/1").c_str(), hard.c_str()) != 0) {
                continue; /* a file system without them */
            }
            save_systems(by_system ? system_playing(form) : "[]");
            g_played = by_system ? Names({wav("A/none"), "", elsewhere}) : Names({"none", form});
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
    /* What stays now is more than the limit by itself, and will not be for ever: the others keep it on their own. */
    g_played = {wav("A/1"), wav("A/2"), wav("A/3")};
    tidy(2100, DSD_APP_TIDY_HELD_BACK, 0);
    tidy(1999, DSD_APP_TIDY_HELD_BACK, 1);
    CHECK(left("A") == "1 2 3 5");
    g_played.clear();
    save_systems(system_playing(wav("A/1")));
    tidy(500, DSD_APP_TIDY_DONE, 3); /* what a saved system plays stays for good */
    CHECK(left("A") == "1");
    return 0;
}

/* A file that is played, under a name that cannot be looked at, can be any of them. */
int
case_kept_unseen() {
    begin();
    share();
    make("A");
    record_five("A");
    dsd_neo_log_set_tap(keep_log, nullptr);
    const std::string alias = std::string(host_dir()) + "/alias.wav";
    for (const bool by_system : {true, false}) {
        g_log.clear();
        save_systems(by_system ? system_playing(alias) : "[]");
        g_played = by_system ? Names() : Names({alias});
        tidy_host_fail_object("/alias.wav", EIO);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        CHECK(times_logged("/alias.wav: ") == 1);
        tidy_host_fail_object(nullptr, 0);
        tidy(by_system ? 4999 : 1000, DSD_APP_TIDY_DONE, by_system ? 1 : 4); /* it is not there */
    }
    /* It can be looked at, but nobody can tell whether it is the same. */
    for (const bool by_system : {true, false}) {
        start_empty();
        make("A");
        record_five("A");
        save_systems(by_system ? system_playing(wav("A/1")) : "[]");
        g_played = by_system ? Names() : Names({wav("A/1")});
        tidy_host_other_kind("A/1.wav");
        tidy(500, DSD_APP_TIDY_HELD_BACK, 0);
        tidy_host_other_kind(nullptr);
        CHECK(left("A") == "1 2 3 4 5");
    }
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
    CHECK(dsd_remove_file((config() + "/library/saved_systems.json").c_str()) == 0);
    tidy(3999, DSD_APP_TIDY_HELD_BACK, 0); /* there is always a store: this one was lost */
    save_systems("[]");
    /* The recordings can be somebody's in the lists of another config folder. */
    const std::string with = data_dir() + "/shared-with";
    const dsd_library::Json noted = dsd_library::read_file(with).text;
    const std::string ours(noted.begin(), noted.end());
    const std::string both = ours.substr(0, ours.size() - 2) + R"(,"/somewhere/else"]})";
    put_text(with, both);
    tidy(3999, DSD_APP_TIDY_HELD_BACK, 0);
    /* Also when they come between the count and the removal. */
    put_text(with, ours);
    int lists = 0;
    g_when_asked = [&with, &both, &lists]() {
        if (g_asked == 2) {
            lists = tidy_host_lists();
            put_text(with, both);
        }
    };
    tidy(3999, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(g_asked == 2 && tidy_host_lists() == lists); /* and nothing is counted again for that */
    g_when_asked = nullptr;
    /* Nobody is waited for longer than the pass may. */
    CHECK(host_longest_pairing_wait_ns() > 0 && host_longest_pairing_wait_ns() <= 250000000);
    /* Without a limit nothing goes, and the others are told of this library all the same. */
    CHECK(dsd_remove_file(with.c_str()) == 0);
    dsd_library::pair_forget_for_test();
    tidy(0, DSD_APP_TIDY_DONE, 0);
    CHECK(is_there(with));
    put_text(with, ours);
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
                save_systems(system_playing(wav("A/2")));
            } else if (g_asked == 3 && !by_system) {
                g_played = {wav("A/2")};
            }
        };
        tidy(3000, DSD_APP_TIDY_DONE, 3);
        CHECK(left("A") == "2 5");
    }
    /* A system that is saved right before the removal of what it plays, after the library was looked at. */
    start_empty();
    save_systems("[]");
    g_played.clear();
    make("A");
    record_five("A");
    g_when_asked = []() {
        if (g_asked == 3) {
            save_systems(system_playing(wav("A/2")));
        }
    };
    tidy(3000, DSD_APP_TIDY_DONE, 3);
    CHECK(left("A") == "2 5");
    /* A start that comes as late as while the uploads are asked for, right before the removal. */
    g_when_asked = nullptr;
    start_empty();
    save_systems("[]");
    g_played.clear();
    make("A");
    record_five("A");
    g_uploads = [](const std::string& path) {
        if (path == wav("A/2") && g_asked == 2) {
            g_played = {path};
        }
        return false;
    };
    tidy(3000, DSD_APP_TIDY_DONE, 3);
    CHECK(left("A") == "2 5");
    g_uploads = nullptr;
    /* It has become more than the limit by itself: the others are within it, and none of them goes any more. */
    start_empty();
    save_systems("[]");
    g_played.clear();
    make("A");
    record_five("A");
    g_when_asked = []() {
        if (g_asked == 3) {
            g_played = {wav("A/2"), wav("A/3"), wav("A/4")};
        }
    };
    tidy(2100, DSD_APP_TIDY_HELD_BACK, 1);
    CHECK(left("A") == "2 3 4 5");
    /* Nobody can tell any more. */
    g_when_asked = []() { g_can_tell = g_asked < 3; };
    g_played.clear();
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 1);
    CHECK(left("A") == "3 4 5");
    g_can_tell = true;
    /* Nobody waits for the pass any more after that was asked, right before the removal. */
    g_when_asked = []() {
        if (g_asked == 2) {
            g_stop = []() {
                g_stop = nullptr; /* said once is enough */
                return true;
            };
        }
    };
    tidy(1000, DSD_APP_TIDY_STOPPED, 0);
    CHECK(left("A") == "3 4 5");
    g_stop = nullptr;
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
    put_file(wav(std::string("A/") + kOldTemp), 1000, kNow - 90000);
    g_uploads = [](const std::string& path) { return path == wav("A/1") || path == wav(std::string("A/") + kOldTemp); };
    tidy(3300, DSD_APP_TIDY_DONE, 3); /* these two count, and "5" is all that fits beside them */
    CHECK(left("A") == std::string("1 5 ") + kOldTemp);
    tidy(2100, DSD_APP_TIDY_HELD_BACK, 0); /* they are over the limit; the last is within it */
    g_uploads = nullptr;
    tidy(2100, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "5");
    /* The newest is too much by itself: the others are within the limit, and none of them goes for its sake. */
    start_empty();
    make("A");
    record("A", "1", 9000, 400);
    record("A", "2", 8000, 400);
    record("A", "3", 7000, 951);
    g_uploads = [](const std::string& path) { return path == wav("A/3"); };
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(left("A") == "1 2 3");
    /* One that is queued after the count is seen right before its removal. */
    g_uploads = [](const std::string& path) { return path == wav("A/2") && g_asked == 2; };
    tidy(1000, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "2");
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
    make_dir(at("B/sub"));
    record("B", "sub/y", 80000);
    dsd_neo_log_set_tap(keep_log, nullptr);
    put_file(wav(std::string("B/") + kOldTemp), 1000, kNow);

    const struct {
        void (*fail)(const char* end, int error);
        const char* end;
        const char* logged; /* the end of the path: the log can have other letters in it */
    } rows[] = {{tidy_host_fail_open, "B/recordings.jsonl", "/B/recordings.jsonl: "},
                {tidy_host_fail_open, "B/folder.json", "/B/folder.json: "},
                {tidy_host_fail_list, "Call recordings", "/Call recordings: "},
                {tidy_host_fail_object, "recordings/B", "/B: "},
                {tidy_host_fail_type, "recordings/B", "/B: "},
                {tidy_host_fail_list, "recordings/B", "/B: "},
                {tidy_host_fail_type, "B/sub", "/B/sub/y.wav: "},
                {tidy_host_fail_mark, "B/x.wav", "/B/x.wav: "},
                {tidy_host_fail_mark, "AA_1.wav", "AA_1.wav: "}};

    for (const auto& row : rows) {
        g_log.clear();
        for (const int times : {1, 2}) {
            row.fail(row.end, EACCES);
            tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
            tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
            tidy(100000, DSD_APP_TIDY_HELD_BACK, 0); /* nobody can tell how much there is */
            CHECK(times_logged(row.logged) == times);
            row.fail(nullptr, 0);
            tidy(100000, DSD_APP_TIDY_DONE, 0); /* it can be read again, and is said again the next time */
        }
    }
    host_remove(wav(std::string("B/") + kOldTemp).c_str());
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

/* What a file system says of a drive that does not answer is not that there is no file. */
int
case_no_device() {
    begin();
    share();
    make("A");
    record_five("A");
    tidy_host_fail_mark("A/5.wav", ENODEV);
    tidy(3000, DSD_APP_TIDY_HELD_BACK, 0);
    tidy_host_fail_mark(nullptr, 0);
    tidy(3000, DSD_APP_TIDY_DONE, 3);
    return 0;
}

/* Lines of a journal that name nothing, @p bytes in all. */
std::string
much(std::size_t bytes) {
    const std::string line = "{\"v\":1,\"type\":\"discard\"}\n";
    std::string out;
    while (out.size() < bytes) {
        out += line;
    }
    return out;
}

/* A journal is read as far as it went at first, however fast it grows, and one that ends before that was not read. */
int
case_growing() {
    begin();
    share();
    make("A");
    record_five("A");
    journal("A", much(100000));
    static int asked; /* 1: for the folder; from 2 on while its journal is read */
    asked = 0;
    g_stop = []() {
        asked++;
        if (g_asked == 0 && asked > 1 && asked < 200) {
            put_file(wav("A/late"), 1000, kNow - 90000);
            journal("A", much(40000) + line_of("late", "late.wav", 1));
        }
        return false;
    };
    tidy(4999, DSD_APP_TIDY_DONE, 1);
    CHECK(asked < 50 && left("A") == "2 3 4 5 late");
    asked = 0;
    g_stop = []() {
        asked++;
        if (asked == 2) {
            put_text(at("A/recordings.jsonl"), "");
        }
        return false;
    };
    dsd_neo_log_set_tap(keep_log, nullptr);
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(times_logged("/A/recordings.jsonl: ") == 1 && left("A") == "2 3 4 5 late");
    return 0;
}

/* A line without an end in a damaged journal is passed over, and not kept. */
int
case_huge_line() {
    begin();
    share();
    make("A");
    record("A", "1", 9000);
    for (int i = 0; i < 40; ++i) {
        journal("A", std::string(std::size_t{1} << 20, 'x'));
    }
    journal("A", "\n");
    record("A", "2", 8000);
#if REPLACES_NEW
    g_largest = 0;
#endif
    tidy(1500, DSD_APP_TIDY_DONE, 1);
    CHECK(left("A") == "2");
#if REPLACES_NEW
    CHECK(g_largest > 0 && g_largest < (std::size_t{48} << 20));
#endif
    return 0;
}

/* ---- Files that change under it ---- */

/* Has @p change happen once, right before the last look at the one with this number in the order of the removals. */
bool g_changed = false;

void
change_before(int number, const std::function<void()>& change) {
    g_changed = false;
    g_when_asked = [number, change]() {
        if (!g_changed && g_asked == number + 1) { /* the first question was for the count */
            g_changed = true;
            change();
        }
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
        change_before(1, change);
        const Pass pass(4200);
        CHECK(g_changed && pass.answer == DSD_APP_TIDY_DONE);
        if (left("A") != expected) {
            DSD_FPRINTF(stderr, "\"%s\" is left, not \"%s\"\n", left("A").c_str(), expected.c_str());
        }
        CHECK(left("A") == expected);
    };
    /* Somebody works on it: it stays, counts as it is now, and the next go. */
    again([]() { put_file(wav("A/1"), 1000, kNow); }, "1 4 5");
    again([]() { put_text(wav("A/1"), "more", "ab"); }, "1 4 5");
    again([]() { put_file(wav("A/1"), 100, kNow - 11200); }, "1 2 3 4 5"); /* it is smaller, and nothing has to go */
    again(
        []() { /* another one, of the same size and time */
               const std::string other = std::string(host_dir()) + "/other";
               put_file(other, 1000, kNow - 11200);
               CHECK(dsd_replace_file_with_temp(other.c_str(), wav("A/1").c_str()) == 0);
        },
        "1 4 5");
    /* Removed by hand, and others with it: what is left is within the limit. */
    again([]() { CHECK(dsd_remove_file(wav("A/1").c_str()) == 0); }, "2 3 4 5");
    again(
        []() {
            CHECK(dsd_remove_file(wav("A/1").c_str()) == 0);
            CHECK(dsd_remove_file(wav("A/4").c_str()) == 0);
        },
        "2 3 5");
    /* It is a folder by now, which is not looked into. */
    again(
        []() {
            CHECK(dsd_remove_file(wav("A/1").c_str()) == 0);
            make_dir(wav("A/1"));
            put_text(wav("A/1") + "/x", "x");
        },
        "2 3 4 5");
    CHECK(is_there(wav("A/1") + "/x"));
    /* It is all there is, and too much: it can go the next time. */
    start_empty();
    make("A");
    record("A", "1", 9000);
    change_before(1, []() { put_text(wav("A/1"), "more", "ab"); });
    tidy(500, DSD_APP_TIDY_HELD_BACK, 0);
    tidy(500, DSD_APP_TIDY_DONE, 1);
    /* The folder is the user's own now. */
    again(
        []() {
            CHECK(dsd_remove_file((at("A") + "/folder.json").c_str()) == 0 && dsd_remove_file(wav("A/1").c_str()) == 0);
        },
        "2 3 4 5");
    return 0;
}

/* The folder B moves away, and one that is nobody's is there, with the recordings and a journal of the same names. */
void
replace_folder() {
    const std::string moved = std::string(host_dir()) + "/moved";
    CHECK(std::rename(at("B").c_str(), moved.c_str()) == 0);
    make_dir(at("B"));
    for (const char* const file : {"/1.wav", "/2.wav", "/recordings.jsonl"}) {
        CHECK(std::rename((moved + file).c_str(), (at("B") + file).c_str()) == 0);
    }
}

/* A journal and the files it names are of one folder: another one is at its place by the time the journal is read, or
   after the count. */
int
case_folder_replaced() {
    begin();
    share();
    for (const bool counted : {false, true}) {
        start_empty();
        make("B");
        record("B", "1", 9000);
        record("B", "2", 8000);
        if (counted) {
            g_stop = []() {
                if (g_asked == 1) {
                    g_stop = nullptr;
                    replace_folder();
                }
                return false;
            };
        } else {
            make("A"); /* its only one is the oldest, and within the limit without those of nobody */
            record("A", "1", 90000);
            tidy_host_before_open("B/recordings.jsonl", replace_folder);
        }
        tidy(1500, DSD_APP_TIDY_DONE, 0);
        CHECK(left("B") == "1 2" && !is_there(at("B") + "/folder.json"));
        CHECK(counted || left("A") == "1");
        host_remove((std::string(host_dir()) + "/moved").c_str());
    }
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
            CHECK(dsd_remove_file(wav("A/3").c_str()) == 0 && dsd_remove_file(wav("A/4").c_str()) == 0);
            tidy_host_later(3600000);
        }
        return false;
    };
    tidy(4200, DSD_APP_TIDY_DONE, 0);
    CHECK(left("A") == "1 2 5");
    return 0;
}

/* A folder is held for removals right after each other in it, but not for long: then it is asked for again. */
int
case_held_shortly() {
    begin();
    share();
    static int asked;
    for (const int later : {0, 40, 60}) {
        static int ms;
        ms = later;
        start_empty();
        make("A");
        record_five("A");
        tidy_host_later(0);
        asked = 0;
        change_before(1, []() {
            tidy_host_later(ms);
            host_before_lock([]() { asked++; });
        });
        tidy(4000, DSD_APP_TIDY_DONE, 2);
        CHECK(asked == (later > 50 ? 1 : 0));
        host_before_lock(nullptr);
        dsd_app_recording_hold* hold = nullptr; /* and is free after that */
        CHECK(dsd_app_recording_folder_hold(at("A").c_str(), &hold) == DSD_APP_RECORDING_LOCKED);
        dsd_app_recording_hold_release(&hold);
    }
    return 0;
}

/* Logging can take as long as it likes: by then nobody waits for the lock between the programs. */
void
keep_log_unlocked(dsd_neo_log_level_t level, const char* text, void* ctx) {
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_file_lock_take((config() + "/library.lock").c_str(), 0, 0, &lock) == DSD_FILE_LOCK_OK);
    dsd_file_lock_release(lock);
    keep_log(level, text, ctx);
}

int
case_refused() {
    begin();
    share();
    make("A");
    record_five("A");
    dsd_neo_log_set_tap(keep_log_unlocked, nullptr);
    tidy_host_fail_remove("/1.wav", EACCES);
    tidy(4000, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "1 4 5" && times_logged("/A/1.wav: ") == 1);
    tidy(2100, DSD_APP_TIDY_DONE, 2);
    CHECK(left("A") == "1" && times_logged("/A/1.wav: ") == 1);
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
    record("B", "old", 900000);
    record("B", "young", 10);
    put_file(wav(std::string("B/") + kOldTemp), 1000, kNow - 90000);
    record("A", "1", 3700);
    record("A", "2", 5);
    set_mark("begin");
    await_mark("records");
    /* Nothing goes from its folder, however old, and what is unfinished there does not count. */
    const std::string theirs = std::string(kOldTemp) + " old young";
    tidy(4000, DSD_APP_TIDY_DONE, 0);
    tidy(3999, DSD_APP_TIDY_DONE, 1);
    CHECK(left("A") == "2" && left("B") == theirs);
    tidy(1, DSD_APP_TIDY_HELD_BACK, 1); /* there is still too much, until that program is through */
    CHECK(left("A").empty() && left("B") == theirs);
    set_mark("let-go");
    await_mark("free");
    tidy(2999, DSD_APP_TIDY_DONE, 1); /* nobody has it: the unfinished one counts */
    CHECK(left("B") == std::string(kOldTemp) + " young");
    /* A session of this program has it. */
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &hold) == DSD_APP_RECORDING_LOCKED);
    tidy(1, DSD_APP_TIDY_DONE, 2);
    CHECK(left("B").empty());
    dsd_app_recording_hold* other = nullptr;
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &other) == DSD_APP_RECORDING_BUSY); /* it has it still */
    dsd_app_recording_hold_release(&hold);
    set_mark("end");
    CHECK(dsd_test_process_wait(second) == 0);
    return 0;
}

/* A start of this program only asks for the folder that another one has, or has it without a lock. */
int
case_only_asked_for() {
    begin();
    make("B");
    dsd_test_process* const second = start_second("record");
    share();
    record("B", "1", 10);
    record("B", "2", 5);
    set_mark("begin");
    await_mark("records");
    static int asked;
    host_before_lock([]() {
        asked++;
        tidy(1500, DSD_APP_TIDY_HELD_BACK, 0);
    });
    dsd_app_recording_hold* hold = nullptr;
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &hold) == DSD_APP_RECORDING_BUSY && asked == 1);
    CHECK(left("B") == "1 2");
    set_mark("let-go");
    await_mark("free");
    host_fail_locks(ENOTSUP);
    CHECK(dsd_app_recording_folder(root().c_str(), "saved", kSystem, "Site A", &hold) == DSD_APP_RECORDING_UNLOCKED);
    host_fail_locks(0);
    CHECK(dsd_app_recording_hold_path(hold) == at("B"));
    tidy(1500, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(left("B") == "1 2");
    dsd_app_recording_hold_release(&hold);
    set_mark("end");
    CHECK(dsd_test_process_wait(second) == 0);
    return 0;
}

/* It wants the folder B from "begin" on, and says whether it could have it. */
int
part_want() {
    await_mark("begin");
    dsd_app_recording_hold* hold = nullptr;
    const dsd_app_recording_answer answer = dsd_app_recording_folder_hold(at("B").c_str(), &hold);
    dsd_app_recording_hold_release(&hold);
    set_mark(answer == DSD_APP_RECORDING_BUSY ? "busy" : "had");
    return 0;
}

/* The session of this program ends right before a removal, and another program wants the folder at that moment. */
int
case_session_ends() {
    begin();
    make("B");
    dsd_test_process* const second = start_second("want");
    share();
    record("B", "1", 9000);
    record("B", "2", 5);
    static dsd_app_recording_hold* session;
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &session) == DSD_APP_RECORDING_LOCKED);
    change_before(1, []() {
        dsd_app_recording_hold_release(&session);
        CHECK(session == nullptr);
        set_mark("begin");
        await_mark("busy");
        CHECK(is_there(wav("B/1")));
    });
    tidy(1500, DSD_APP_TIDY_DONE, 1);
    CHECK(g_changed && left("B") == "2");
    CHECK(dsd_test_process_wait(second) == 0);
    dsd_app_recording_hold* hold = nullptr; /* the pass gave back the last hand */
    CHECK(dsd_app_recording_folder_hold(at("B").c_str(), &hold) == DSD_APP_RECORDING_LOCKED);
    dsd_app_recording_hold_release(&hold);
    return 0;
}

/* Another program takes the folder after it was counted, and before anything goes: finished ones or an unfinished one.
   */
int
case_taken_meanwhile() {
    begin();
    for (const bool unfinished : {false, true}) {
        start_empty();
        make("B");
        dsd_test_process* const second = start_second("record");
        if (!unfinished) {
            share();
        }
        record("B", "1", 10);
        record("B", "2", 5);
        if (unfinished) {
            put_file(wav(std::string("B/") + kOldTemp), 1000, kNow - 90000);
        }
        g_stop = []() {
            if (g_asked == 1) {
                g_stop = nullptr;
                set_mark("begin");
                await_mark("records");
            }
            return false;
        };
        tidy(1500, DSD_APP_TIDY_HELD_BACK, 0);
        CHECK(left("B") == (unfinished ? "1 2 " + std::string(kOldTemp) : std::string("1 2")));
        set_mark("let-go");
        set_mark("end");
        CHECK(dsd_test_process_wait(second) == 0);
        dsd_test_mark_clear(host_dir(), "free");
    }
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
    tidy(1500, DSD_APP_TIDY_HELD_BACK, 0); /* less than the two, and enough for the one that was there before */
    CHECK(left("B") == "new old");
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
    char* end = nullptr;
    const int number = static_cast<int>(std::strtol(g_word.c_str(), &end, 10));
    CHECK(end != g_word.c_str() && *end == '\0');
    change_before(number, []() {
        set_mark("stopped");
        (void)dsd_test_mark_await(host_dir(), "never");
    });
    return Pass(kManyLimit).answer;
}

int
case_killed() {
    begin();
    record_many();
    dsd_test_process* const second = start_second("stop", "20");
    await_mark("stopped");
    share(); /* that takes the lock for a moment, which would hold back a pass that runs */
    tidy(kManyLimit, DSD_APP_TIDY_SKIPPED, 0);
    CHECK(dsd_test_process_kill(second) == 0);
    await_free(at("tidy.lock"));
    await_free(at("A/recordings.lock"));
    await_free(at("B/recordings.lock"));
    tidy(kManyLimit, DSD_APP_TIDY_DONE, 2 * kMany - 19 - kManyLeft); /* 19 went before */
    check_many_left();
    return 0;
}

/* Passes of two programs at once, the first one inside of the other: together they remove what one would. */
int
part_at_once() {
    share();
    change_before(1, []() {
        set_mark("inside");
        await_mark("go");
    });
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
    await_mark("inside");
    share(); /* as above */
    tidy(kManyLimit, DSD_APP_TIDY_SKIPPED, 0);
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

/* It has the lock of the library from "holds" to "let-go", as a program that saves a system. */
int
part_hold_library() {
    dsd_file_lock* lock = nullptr;
    await_mark("begin");
    CHECK(dsd_file_lock_take((config() + "/library.lock").c_str(), 0, 0, &lock) == DSD_FILE_LOCK_OK);
    set_mark("holds");
    await_mark("let-go");
    dsd_file_lock_release(lock);
    return 0;
}

/* The saved systems cannot be asked now: a moment is waited for them, and no longer. */
int
case_library_busy() {
    begin();
    make("A");
    record_five("A");
    dsd_test_process* const second = start_second("hold-library");
    share();
    set_mark("begin");
    await_mark("holds");
    tidy_host_later(-1);
    const uint64_t began = dsd_time_monotonic_ns();
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    const uint64_t waited = dsd_time_monotonic_ns() - began;
    CHECK(waited >= 200000000U && waited < 30000000000U);
    tidy(5000, DSD_APP_TIDY_DONE, 0); /* nobody has to be asked */
    set_mark("let-go");
    CHECK(dsd_test_process_wait(second) == 0);
    await_free(config() + "/library.lock");
    tidy_host_later(0);
    tidy(1000, DSD_APP_TIDY_DONE, 5);
    return 0;
}

int
case_no_locks() {
    begin();
    share();
    make("A");
    record_five("A");
    put_file(wav(std::string("A/") + kOldTemp), 1000, kNow - 90000);
    dsd_file_lock* lock = nullptr;
    host_fail_locks(ENOTSUP);
    tidy(1000, DSD_APP_TIDY_NO_LOCKS, 0);
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_UNSUPPORTED && lock == nullptr);
    host_fail_locks(EIO);
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_FAILED && errno == EIO);
    /* That is said once, and again when it had been had meanwhile. */
    dsd_neo_log_set_tap(keep_log, nullptr);
    host_fail_locks(0);
    tidy(100000, DSD_APP_TIDY_DONE, 0);
    for (const int times : {1, 2}) {
        host_fail_locks(EIO);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
        CHECK(times_logged("/tidy.lock: ") == times);
        host_fail_locks(0);
        tidy(100000, DSD_APP_TIDY_DONE, 0);
    }
    /* Only the folder has none: it can be another program's. */
    host_fail_locks(0);
    for (const int error : {ENOTSUP, EACCES}) {
        static int fails;
        fails = error;
        host_before_lock([]() { host_before_lock([]() { host_fail_locks(fails); }); });
        tidy(1, DSD_APP_TIDY_HELD_BACK, 0);
        host_fail_locks(0);
    }
    CHECK(left("A") == std::string("1 2 3 4 5 ") + kOldTemp);
    /* Whoever cannot tell about one folder removes nothing from another one. */
    host_before_lock([]() {
        host_before_lock([]() {
            host_fail_locks(EIO);
            tidy_host_before_open("B/folder.json", []() { host_fail_locks(0); });
        });
    });
    make("B");
    record_five("B");
    tidy(1000, DSD_APP_TIDY_HELD_BACK, 0);
    CHECK(left("B") == "1 2 3 4 5");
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
    static std::string before_stop;
    g_stop = []() {
        before_stop = left("A");
        return ++asked == stops_at;
    };
    std::size_t removed = 0;
    int stopped = 0;
    for (stops_at = 1;; ++stops_at) {
        asked = 0;
        const Pass pass(999); /* one alone is too much: none stays, wherever the passes stop */
        removed += pass.removed;
        if (pass.answer == DSD_APP_TIDY_DONE) {
            break;
        }
        CHECK(pass.answer == DSD_APP_TIDY_STOPPED && asked == stops_at && left("A") == before_stop);
        stopped++;
    }
    CHECK(stopped >= 3 && removed == 5 && left("A").empty());
    /* In the middle of a long journal, and of many files. */
    make("B");
    std::string lines;
    for (int i = 0; i < 1000; ++i) {
        lines += line_of("b" + std::to_string(i), "none" + std::to_string(i) + ".wav", 1);
    }
    journal("B", lines);
    stops_at = 0;
    asked = 0;
    tidy(1000, DSD_APP_TIDY_DONE, 0);
    CHECK(asked >= 2 + 1000 / 64);
    /* And of many unfinished ones, which are listed and then looked at. */
    make("C");
    for (int i = 0; i < 400; ++i) {
        put_file(at("C/TEMP_20260921_010203_00000000000000AA_") + std::to_string(i), 1, kNow);
    }
    const int before = asked;
    asked = 0;
    tidy(1000, DSD_APP_TIDY_DONE, 0);
    CHECK(asked >= before + 2 * (400 / 64));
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
    for (const std::string& file : {elsewhere + "/x.wav", elsewhere + "/deep/x.wav", wav("A/x"), wav("A/real/x")}) {
        put_file(file, 1000, kNow - 9000);
    }
    /* A recording, a folder on the way to one, and the owner's folder. */
    CHECK(host_link((elsewhere + "/x.wav").c_str(), wav("A/linked").c_str(), 0) == 1);
    CHECK(host_link((elsewhere + "/x.wav").c_str(), (wav(std::string("A/") + kOldTemp)).c_str(), 0) == 1);
    CHECK(host_link((elsewhere + "/deep").c_str(), at("A/deep").c_str(), 1) == 1);
    CHECK(host_link(at("A").c_str(), at("B").c_str(), 1) == 1);
    journal("A", line_of("1", "linked.wav", 1) + line_of("2", "deep/x.wav", 1) + line_of("3", "x.wav", 1)
                     + line_of("4", "real/x.wav", 2));
    tidy(2000, DSD_APP_TIDY_DONE, 0);
    tidy(1999, DSD_APP_TIDY_DONE, 1);
    CHECK(!is_there(wav("A/x")) && is_there(wav("A/real/x")));
    /* The user may have the whole root elsewhere. */
    save_systems(system_playing(link + "/A/real/x.wav"));
    CHECK(Pass(1, link).answer == DSD_APP_TIDY_DONE && is_there(wav("A/real/x")));
    save_systems("[]");
    const Pass through(1, link);
    CHECK(through.answer == DSD_APP_TIDY_DONE && through.removed == 1 && !is_there(wav("A/real/x")));
    CHECK(is_there(elsewhere + "/x.wav") && is_there(elsewhere + "/deep/x.wav") && is_there(wav("A/linked")));
    /* A link takes a place right before the removal: of the file, of a folder on the way, of the owner's folder. It
       leads to that folder, moved, with the very same recordings in it. */
    const std::string moved = std::string(host_dir()) + "/moved";
    for (const char* const place : {"A/1.wav", "A/real", "A"}) {
        const bool folder = std::strcmp(place, "A/1.wav") != 0;
        const std::string from = at(place);
        const std::string to = folder ? moved : elsewhere + "/x.wav";
        bool swapped = false;
        start_empty();
        make("A");
        make_dir(at("A/real"));
        record("A", "1", 9500);
        record("A", "real/2", 9000);
        if (std::strcmp(place, "A/real") == 0) {
            save_systems(system_playing(wav("A/1"))); /* so that the other one is the first to go */
        }
        change_before(1, [&]() {
            swapped = std::rename(from.c_str(), moved.c_str()) == 0;
            CHECK(!swapped || host_link(to.c_str(), from.c_str(), folder ? 1 : 0) == 1);
        });
        CHECK(Pass(1).answer == DSD_APP_TIDY_DONE && g_changed);
        /* Windows moves no folder with an open file in it, which its lock file is then. */
        CHECK(swapped || (DSD_PLATFORM_WIN_NATIVE && std::strcmp(place, "A") == 0));
        dsd_path_type type = DSD_PATH_TYPE_OTHER; /* the link itself is still there as well */
        CHECK(!swapped || (dsd_path_type_nofollow(from.c_str(), &type) == 1 && type == DSD_PATH_TYPE_LINK));
        CHECK(is_there(elsewhere + "/x.wav"));
        CHECK(!swapped || !folder || is_there(moved + (std::strcmp(place, "A") == 0 ? "/real/2.wav" : "/2.wav")));
        CHECK(!swapped || std::strcmp(place, "A") != 0 || is_there(moved + "/1.wav"));
        host_remove(from.c_str());
        host_remove(moved.c_str());
        save_systems("[]");
    }
    g_when_asked = nullptr;
    /* A journal that is a link is none that can be read. */
    start_empty();
    make("A");
    put_text(elsewhere + "/journal", "");
    CHECK(host_link((elsewhere + "/journal").c_str(), (at("A") + "/recordings.jsonl").c_str(), 0) == 1);
    tidy(1, DSD_APP_TIDY_HELD_BACK, 0);
    /* So is no lock file taken through one. */
    start_empty();
    make("A");
    record_five("A");
    CHECK(host_link((elsewhere + "/none").c_str(), at("tidy.lock").c_str(), 0) == 1);
    tidy(1, DSD_APP_TIDY_HELD_BACK, 0);
    dsd_file_lock* lock = nullptr;
    CHECK(dsd_app_recording_tidy_lock(root().c_str(), &lock) == DSD_FILE_LOCK_FAILED && lock == nullptr);
    CHECK(!is_there(elsewhere + "/none") && left("A") == "1 2 3 4 5");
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
            g_stop = [go]() { /* at the start, while it counts, after a removal */
                              static int asked = 0;
                              asked++;
                              if (when < 2 ? asked == (when == 0 ? 1 : 3) : !is_there(wav("A/1"))) {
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
    while (at(name).size() + path.size() + 64 < most) {
        path += (path.empty() ? "" : "/") + std::string(50, 'd');
        make_dir(at(name) + "/" + path);
    }
    path += "/" + std::string(most - at(name).size() - path.size() - 2 - 4, 'f'); /* and ".wav" */
    record(name, path, 9000);
    record(name, "\xF0\x9F\x93\xBB 1", 8000);
    record(name, "b", 7000);
    CHECK(wav(name + "/" + path).size() == most);
    save_systems(system_playing(at(name) + "/\xF0\x9F\x93\xBB 1.wav"));
    tidy(2999, DSD_APP_TIDY_DONE, 1);
    CHECK(!is_there(wav(name + "/" + path)));
    tidy(1500, DSD_APP_TIDY_DONE, 1);
    CHECK(left(name) == "\xF0\x9F\x93\xBB 1");
    /* One that begins with a byte order mark, which is part of its name. */
    const std::string marked = "\xEF\xBB\xBFZ (marked)";
    make(marked);
    record(marked, "1", 9000);
    tidy(1500, DSD_APP_TIDY_DONE, 1);
    CHECK(left(marked).empty());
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

/* A played file that is named from the folder another program was started in: all with its name stay. */
int
case_relative() {
    begin();
    share();
    make("A");
    make("B");
    for (const char* const folder : {"A", "B"}) {
        record(folder, "1", 9000);
        record(folder, "2", 8000);
        record(folder, "3", 7500);
        record(folder, "Caf\xC3\xA9", 9500);
    }
    save_systems(R"([{"uid":")" + std::string(kSystem)
                 + R"(","name":"Replay","sourceType":"usb","extraArgs":"-i old/1.WAV"}])");
    tidy(4000, DSD_APP_TIDY_DONE, 5);
    CHECK(left("A") == "1" && left("B") == "1 3");
    save_systems(R"([{"uid":")" + std::string(kSystem)
                 + "\",\"name\":\"Replay\",\"sourceType\":\"file\",\"filePath\":\"CAF\xC3\x89.wav\"}]");
    record("A", "Caf\xC3\xA9", 9500);
    tidy(1, DSD_APP_TIDY_DONE, 3);
    CHECK(left("A") == "Caf\xC3\xA9" && left("B").empty());
    return 0;
}

/* The limit of the shared settings, as it is when the pass is made. */
int
case_shared_limit() {
    begin();
    share();
    const auto save_settings = [](const std::string& text) {
        const std::string path = config() + "/library/settings.json";
        put_text(path + ".put", text);
        CHECK(dsd_replace_file_with_temp((path + ".put").c_str(), path.c_str()) == 0);
    };
    save_systems("[]");
    make("A");
    record_five("A");
    /* One more than 250 MB, of which only the last byte is written. */
    record("A", "6", 7200);
    std::FILE* const fp = dsd_fopen_private(wav("A/6").c_str(), "wb");
    CHECK(fp != nullptr && std::fseek(fp, 251L * 1024 * 1024, SEEK_SET) == 0 && std::fputc('w', fp) == 'w');
    CHECK(std::fclose(fp) == 0);
    tidy_host_set_time(wav("A/6").c_str(), kNow - 7200);
    tidy(DSD_APP_TIDY_SHARED_LIMIT, DSD_APP_TIDY_DONE, 0); /* 1000 MB, where none is stored */
    save_settings(R"({"recording/limitMb":0})");
    tidy(DSD_APP_TIDY_SHARED_LIMIT, DSD_APP_TIDY_DONE, 0);
    for (const char* const damaged : {"no store", "[]"}) {
        save_settings(damaged);
        tidy(DSD_APP_TIDY_SHARED_LIMIT, DSD_APP_TIDY_HELD_BACK, 0);
    }
    CHECK(left("A") == "1 2 3 4 5 6");
    /* It is changed to none right before the first removal, and then back. */
    save_settings(R"({"recording/limitMb":250})");
    g_when_asked = [&save_settings]() {
        if (g_asked == 2) {
            save_settings(R"({"recording/limitMb":0})");
        }
    };
    tidy(DSD_APP_TIDY_SHARED_LIMIT, DSD_APP_TIDY_DONE, 0);
    g_when_asked = nullptr;
    save_settings(R"({"recording/limitMb":250})");
    tidy(DSD_APP_TIDY_SHARED_LIMIT, DSD_APP_TIDY_DONE, 6);
    CHECK(left("A").empty());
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
    save_systems(system_playing(wav("A/1")));
    CHECK(dsd_app_recording_tidy(&request, nullptr) == DSD_APP_TIDY_HELD_BACK && left("A") != "1");
    const std::string data = data_dir(); /* without it nobody knows whose the recordings are */
    request.data_dir = data.c_str();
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
    {"kept_unseen", case_kept_unseen},
    {"not_told", case_not_told},
    {"asked_again", case_asked_again},
    {"uploads", case_uploads},
    {"unreadable", case_unreadable},
    {"no_device", case_no_device},
    {"growing", case_growing},
    {"huge_line", case_huge_line},
    {"changed", case_changed},
    {"folder_replaced", case_folder_replaced},
    {"held_shortly", case_held_shortly},
    {"stale", case_stale},
    {"refused", case_refused},
    {"other_tidies", case_other_tidies},
    {"other_records", case_other_records},
    {"only_asked_for", case_only_asked_for},
    {"session_ends", case_session_ends},
    {"taken_meanwhile", case_taken_meanwhile},
    {"published_meanwhile", case_published_meanwhile},
    {"killed", case_killed},
    {"at_once", case_at_once},
    {"library_busy", case_library_busy},
    {"no_locks", case_no_locks},
    {"stop", case_stop},
    {"links", case_links},
    {"root_gone", case_root_gone},
    {"names", case_names},
    {"relative", case_relative},
    {"shared_limit", case_shared_limit},
    {"arguments", case_arguments},
    {"many", case_many},
};

const Named kParts[] = {
    {"hold-lock", part_hold_lock},       {"record", part_record}, {"want", part_want},
    {"hold-library", part_hold_library}, {"stop", part_stop},     {"at-once", part_at_once},
};

/* Runs @p test in a new temporary folder. */
int
in_folder(const std::function<int()>& test) {
    host_make();
    const int rc = host_has_locks() ? test() : host_not_checked("locks: this file system has none");
    host_before_lock(nullptr);
    host_fail_locks(0); // a case can end with locks that fail, and the slot is given back with one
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
