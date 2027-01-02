// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The desktop window's sessions, through the real bootstrap and engine (apps/dsd-gui/engine_run.h).
 *
 * A stop ends a session wherever it lands: before the session exists, while its options are read, before the engine
 * starts, while it decodes. One session after another starts clean, whatever the last one left: a stop, a failure or a
 * replay's clock. No radio and no sound card: file, UDP and replay inputs, null output.
 */

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/timing.h>
#include <dsd-neo/runtime/bootstrap.h>
#include <dsd-neo/runtime/config.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/exitflag.h>
#include <dsd-neo/runtime/input_failure.h>
#include <stdint.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#endif

#include "engine_run.h"
#include "gui_test_ports.h"
#include "test_env.h"
#include "test_support.h"

using dsd_gui::EngineRun;
using dsd_gui::RunEnd;
using dsd_gui::RunPhase;
using dsd_gui::RunStatus;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        DSD_FPRINTF(stderr, "FAIL: %s\n", label);
        g_failures++;
    }
}

constexpr uint64_t kWaitMs = 20000;

char g_audio[DSD_TEST_PATH_MAX];

void
put_le(std::vector<uint8_t>* out, uint32_t value, int bytes) {
    for (int i = 0; i < bytes; i++) {
        out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFFU));
    }
}

/* A tenth of a second of silence, 48 kHz, 16 bit, mono. */
bool
write_audio(const char* path) {
    constexpr uint32_t kRate = 48000U;
    constexpr uint32_t kDataBytes = 4800U * 2U;
    std::vector<uint8_t> wav;
    const std::string riff = "RIFF";
    const std::string fmt = "WAVEfmt ";
    const std::string data = "data";
    wav.insert(wav.end(), riff.begin(), riff.end());
    put_le(&wav, 36U + kDataBytes, 4);
    wav.insert(wav.end(), fmt.begin(), fmt.end());
    put_le(&wav, 16U, 4);
    put_le(&wav, 1U, 2); // PCM
    put_le(&wav, 1U, 2);
    put_le(&wav, kRate, 4);
    put_le(&wav, kRate * 2U, 4);
    put_le(&wav, 2U, 2);
    put_le(&wav, 16U, 2);
    wav.insert(wav.end(), data.begin(), data.end());
    put_le(&wav, kDataBytes, 4);
    wav.resize(wav.size() + kDataBytes, 0U);
    FILE* fp = dsd_fopen_private(path, "wb");
    if (fp == nullptr) {
        return false;
    }
    const bool ok = fwrite(wav.data(), 1U, wav.size(), fp) == wav.size();
    return fclose(fp) == 0 && ok;
}

std::vector<std::string>
file_args() {
    return {"--frontend", "none", "-i", g_audio, "-o", "null", "-fa"};
}

std::vector<std::string>
endless_args() {
    return {"--frontend", "none", "-i", dsd_test_endless_udp_input(), "-o", "null", "-fa"};
}

bool
wait_for_phase(const EngineRun& run, RunPhase phase) {
    const uint64_t start = dsd_realtime_mono_ms();
    while (run.status().phase != phase) {
        if (dsd_realtime_mono_ms() - start > kWaitMs) {
            return false;
        }
        dsd_sleep_ms(2);
    }
    return true;
}

RunStatus
run_to_end(std::vector<std::string> args) {
    EngineRun run;
    run.execute(std::move(args));
    return run.status();
}

void
test_a_file_plays_to_its_end() {
    const RunStatus status = run_to_end(file_args());
    check("file: ended", status.phase == RunPhase::Ended && status.end == RunEnd::Completed);
    check("file: no failure", status.failure.kind == DSD_INPUT_FAILURE_NONE && status.code == 0);
}

/* The stop is asked for on the session's own thread, at the point named: no later instruction of the session runs first. */
void
test_a_stop_at_each_point() {
    for (const char* point : {"init", "configure", "run"}) {
        EngineRun* target = nullptr;
        EngineRun run([&target, point](const char* at) {
            if (strcmp(at, point) == 0) {
                target->requestStop(true);
            }
        });
        target = &run;
        run.execute(endless_args());
        const RunStatus status = run.status();
        char label[64];
        DSD_SNPRINTF(label, sizeof label, "stop at %s: cancelled, not failed", point);
        check(label, status.phase == RunPhase::Ended && status.end == RunEnd::Cancelled);
    }
}

void
test_a_stop_before_the_session() {
    EngineRun run;
    run.requestStop(false);
    dsd_exitflag_store(0);
    run.execute(endless_args());
    check("stop before: cancelled", run.status().end == RunEnd::Cancelled);
    // It never touched the process's own request, which could have been another session's.
    check("stop before: the engine was not told", dsd_exitflag_load() == 0);
}

void
test_a_stop_while_decoding() {
    EngineRun run;
    std::thread session([&run] { run.execute(endless_args()); });
    check("decoding: running", wait_for_phase(run, RunPhase::Running));
    run.requestStop(true);
    check("decoding: ends", wait_for_phase(run, RunPhase::Ended));
    session.join();
    check("decoding: cancelled", run.status().end == RunEnd::Cancelled);
    run.requestStop(true); // after the end: nothing
    check("decoding: a late stop changes nothing", run.status().end == RunEnd::Cancelled);
}

void
test_failures() {
    RunStatus status = run_to_end({"--frontend", "none", "-i", std::string(g_audio) + ".absent", "-o", "null", "-fa"});
    check("absent file: failed", status.end == RunEnd::Failed && status.code != 0);
    check("absent file: says so", status.failure.kind == DSD_INPUT_FAILURE_FILE);
#if !DSD_PLATFORM_WIN_NATIVE
    // One with no writer would hold the session past any stop.
    const std::string pipe = std::string(g_audio) + "-pipe";
    check("named pipe: set up", mkfifo(pipe.c_str(), 0600) == 0);
    status = run_to_end({"--frontend", "none", "-i", pipe, "-o", "null", "-fa"});
    check("named pipe: refused", status.end == RunEnd::Failed && status.error.find("named pipe") != std::string::npos);
    status = run_to_end({"--frontend", "none", "-i", g_audio, "-o", "null", "-fa", "-c", pipe});
    check("named pipe: refused as an output",
          status.end == RunEnd::Failed && status.error.find("named pipe") != std::string::npos);
    check("named pipe: gone", remove(pipe.c_str()) == 0);
#endif
    status = run_to_end({"--frontend", "none", "--no-such-option"});
    check("bad option: failed", status.end == RunEnd::Failed && status.failure.kind == DSD_INPUT_FAILURE_CONFIGURATION);
    status = run_to_end({});
    check("no options: failed, and nothing asked",
          status.end == RunEnd::Failed && status.failure.kind == DSD_INPUT_FAILURE_CONFIGURATION);
    status = run_to_end({"-h"});
    check("a one-shot option is no session", status.end == RunEnd::Failed);
}

/* What one session leaves behind, a raised stop among it, does not reach the next. */
void
test_one_after_another() {
    for (int i = 0; i < 3; i++) {
        test_a_stop_while_decoding();
        const RunStatus status = run_to_end(file_args());
        check("after a stop: the next plays to its end", status.end == RunEnd::Completed);
    }
    test_failures();
    check("after a failure: the next plays to its end", run_to_end(file_args()).end == RunEnd::Completed);
#ifdef USE_RADIO
    char meta[DSD_TEST_PATH_MAX];
    if (dsd_test_path_join(meta, sizeof meta, DSD_NEO_TEST_IQ_FIXTURE_DIR, "p25p1_cqpsk_cc.iq.json") != 0) {
        check("replay: fixture path", false);
        return;
    }
    check("replay: to its end",
          run_to_end({"--frontend", "none", "-f1", "-mq", "--iq-replay", meta, "-o", "null"}).end == RunEnd::Completed);
    test_a_stop_while_decoding();
    check("after a replay: the next plays to its end", run_to_end(file_args()).end == RunEnd::Completed);
#endif
}

std::string
text_of(const std::string& path) {
    std::string text(65536, '\0');
    FILE* fp = dsd_fopen_existing_regular_file(path.c_str(), "rb");
    if (fp == nullptr) {
        return "";
    }
    text.resize(fread(&text[0], 1U, text.size(), fp));
    return fclose(fp) == 0 ? text : "";
}

/* A config from a list is the same file after its session, byte for byte and by its time, where a typed session saves
   into it. Then one from the shared library has no config at all, and a config that is gone is not made. */
void
test_a_listed_config_is_not_written(const char* dir) {
    const std::string config = std::string(dir) + "/listed.ini";
    std::string audio = g_audio;
    std::replace(audio.begin(), audio.end(), '\\', '/');
    const std::string text = "# mine\n[input]\nsource = \"file\"\nfile_path = \"" + audio
                             + "\"\n[mode]\ndecode = \"dmr\"\n[profile.car]\nmode.decode = \"nxdn48\"\n";
    FILE* fp = dsd_fopen_private(config.c_str(), "wb");
    check("listed: set up", fp != nullptr && fputs(text.c_str(), fp) >= 0 && fclose(fp) == 0);

    dsd_file_mark_t before = {};
    dsd_file_mark_t after = {};
    check("listed: a look", dsd_path_file_mark(config.c_str(), &before) == 0);
    for (const char* profile : {"", "car"}) {
        const dsd_gui::RunSource listed = {DSD_START_LISTED_CONFIG, config, profile};
        EngineRun run;
        run.execute({"--frontend", "none", "-o", "null"}, listed);
        check("listed: plays to its end", run.status().end == RunEnd::Completed && run.status().ran);
        check("listed: the same file", dsd_path_file_mark(config.c_str(), &after) == 0
                                           && dsd_file_mark_same(&before, &after) == 1 && text_of(config) == text);
    }
    /* A typed start would take this one, and save into it, as the last run here shows. */
    check("library: a config is named", dsd_test_setenv("DSD_NEO_CONFIG", config.c_str(), 1) == 0);
    EngineRun library;
    library.execute({"--frontend", "none", "-o", "null", "-fs", "-i", g_audio}, {DSD_START_LIBRARY, "", ""});
    check("library: plays to its end", library.status().end == RunEnd::Completed);
    check("library: no config is made", dsd_path_exists_nofollow(dsd_user_config_default_path()) == 0);
    check("library: the same file", text_of(config) == text);

    check("typed: plays to its end",
          run_to_end({"--frontend", "none", "-o", "null", "-fs", "-i", g_audio}).end == RunEnd::Completed);
    check("typed: saves into it", text_of(config) != text && text_of(config).find("[mode]") != std::string::npos);
    check("library: none is named", dsd_test_unsetenv("DSD_NEO_CONFIG") == 0);

    check("listed: gone", remove(config.c_str()) == 0);
    EngineRun gone;
    gone.execute({"--frontend", "none", "-o", "null"}, {DSD_START_LISTED_CONFIG, config, ""});
    const RunStatus status = gone.status();
    check("gone: refused with its reason", status.end == RunEnd::Failed && !status.ran
                                               && status.failure.kind == DSD_INPUT_FAILURE_CONFIGURATION
                                               && status.error.find("the file is not there") != std::string::npos);
    check("gone: none is made", dsd_path_exists_nofollow(config.c_str()) == 0);
}

/* The window can have begun the use of the shared files for a session that ends before the bootstrap. */
void
test_shared_files_are_given_back(const char* dir) {
    if (dsd_managed_share(dir, "desktop window") != DSD_MANAGED_SHARED) {
        DSD_FPRINTF(stderr, "not checked: this file system has no locks\n");
        return;
    }
    const auto used = [] {
        dsd_file_lock* lock = nullptr;
        check("shared: the lock", dsd_managed_lock(0, UINT64_MAX, &lock) == DSD_MANAGED_OK);
        const bool used = dsd_managed_anybody_uses() != 0;
        dsd_file_lock_release(lock);
        return used;
    };
    for (const bool stopped : {true, false}) {
        check("shared: begun", dsd_managed_session_begin() == 0 && used());
        EngineRun run;
        if (stopped) {
            run.requestStop(false);
        }
        run.execute(stopped ? endless_args() : std::vector<std::string>());
        check("shared: nothing was run", !run.status().ran);
        check("shared: given back", !used());
    }
    /* Windows removes no file that is open: an end while the lock is taken lets go of this program's slot. */
    dsd_file_lock* lock = nullptr;
    (void)dsd_file_lock_take((std::string(dir) + "/library.lock").c_str(), 0, 0U, &lock);
    (void)dsd_managed_session_begin();
    dsd_managed_session_end();
    dsd_file_lock_release(lock);
}

} // namespace

int
main() {
    char dir[DSD_TEST_PATH_MAX];
    if (!dsd_test_mkdtemp(dir, sizeof dir, "gui_engine_run")
        // The caller's settings file: the decoder saves into it what a session ran with.
        || dsd_test_isolate_env(dir) != 0 || dsd_test_path_join(g_audio, sizeof g_audio, dir, "a.wav") != 0
        || !write_audio(g_audio)) {
        DSD_FPRINTF(stderr, "FAIL: the fixtures could not be made\n");
        return 1;
    }
    test_a_file_plays_to_its_end();
    test_a_stop_before_the_session();
    test_a_stop_at_each_point();
    test_one_after_another();
    test_a_listed_config_is_not_written(dir);
    check("the folder goes", remove(g_audio) == 0 && dsd_test_rmdir(dir) == 0);
    check("another folder", dsd_test_mkdtemp(dir, sizeof dir, "gui_engine_run") != nullptr);
    test_shared_files_are_given_back(dir);
    check("it goes", dsd_remove_tree(dir) == 0);
    if (g_failures == 0) {
        DSD_FPRINTF(stdout, "GUI_ENGINE_RUN: all passed\n");
    }
    return g_failures == 0 ? 0 : 1;
}
