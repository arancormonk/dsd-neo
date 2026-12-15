// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/log.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
static std::atomic<int> calls{0};
static std::atomic<bool> g_record{false};
static std::mutex g_texts_lock;
static std::vector<std::string> g_texts;

static void
// cppcheck-suppress constParameterCallback -- signature must match dsd_neo_log_tap_fn.
tap(dsd_neo_log_level_t level, const char* text, void* ctx) {
    if (!text || ctx != &calls) {
        std::abort();
    }
    if (g_record.load()) {
        {
            std::lock_guard<std::mutex> guard(g_texts_lock);
            g_texts.emplace_back(text);
        }
        /* A record logged from inside the tap is not tapped again, whatever its kind. */
        LOG_INFO_CONT("nested");
        return;
    }
    if (level != LOG_LEVEL_WARN) {
        std::abort();
    }
    ++calls;
    dsd_neo_log_write(LOG_LEVEL_INFO, "nested\n");
}

int
main() {
    dsd_neo_log_set_tap(tap, &calls);
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([] {
            for (int j = 0; j < 100; ++j) {
                dsd_neo_log_write(LOG_LEVEL_WARN, "record %d\n", j);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    if (calls != 400) {
        return 1;
    }

    /* The tap gets each message as formatted: the separator a diagnostic gets on an open stderr line, and the line
       kind of a continuation or a prefix, are stderr's business only (#1037). */
    g_record.store(true);
    DSD_FPRINTF(stderr, "an open line");
    LOG_INFO("diagnostic\n");
    DSD_FPRINTF(stderr, "an open line");
    LOG_INFO_CONT(" continued");
    LOG_INFO_PREFIX("Hashed ");
    LOG_INFO("Key [%s]\n", "065536");
    g_record.store(false);
    const std::vector<std::string> expected = {"diagnostic\n", " continued", "Hashed ", "Key [065536]\n"};
    std::lock_guard<std::mutex> guard(g_texts_lock);
    return g_texts == expected ? 0 : 1;
}
