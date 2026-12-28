// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the decoder prints reaches the window's Diagnostics (apps/dsd-gui/console_capture.h).
 */

#include <condition_variable>
#include <cstdio>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/runtime/log.h>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "console_capture.h"

using dsd_gui::ConsoleCapture;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        DSD_FPRINTF(stdout, "FAIL: %s\n", label);
        g_failures++;
    }
}

size_t
count(const std::string& text, const std::string& part) {
    size_t n = 0;
    for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) {
        n++;
    }
    return n;
}

/* Text in order; the log's messages are not in it, but end an open line. */
void
test_text() {
    std::string got;
    {
        const ConsoleCapture capture([&got](const char* bytes, size_t len) { got.append(bytes, len); });
        DSD_FPRINTF(stderr, "Sync: +P25p1 ");
        DSD_FPRINTF(stderr, "NAC: %03X\n", 0x293);
        DSD_FPRINTF(stderr, "open");
        LOG_INFO("a log message\n");
        DSD_FPRINTF(stderr, "next\n");
    }
    check("text", got == "Sync: +P25p1 NAC: 293\nopen\nnext\n");
    DSD_FPRINTF(stderr, "after\n");
    check("nothing after the end", got.find("after") == std::string::npos);
}

/* Every line of every thread, whole. */
void
test_threads() {
    std::string got;
    constexpr int kThreads = 4;
    constexpr int kLines = 500;
    {
        const ConsoleCapture capture([&got](const char* bytes, size_t len) { got.append(bytes, len); });
        std::vector<std::thread> threads;
        threads.reserve(kThreads);
        for (int t = 0; t < kThreads; t++) {
            threads.emplace_back([t] {
                for (int i = 0; i < kLines; i++) {
                    DSD_FPRINTF(stderr, "<line %d %d>\n", t, i);
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
    }
    check("threads: every line", count(got, ">\n<line ") == kThreads * kLines - 1);
}

/* A sink that stands still, and prints itself: nobody who prints waits for it. */
void
test_a_stuck_sink() {
    std::mutex lock;
    std::condition_variable changed;
    bool inside = false;
    bool go = false;
    std::string got;
    const std::string line = std::string(1000, 'x') + "\n";
    {
        const ConsoleCapture capture([&](const char* bytes, size_t len) {
            std::unique_lock<std::mutex> guard(lock);
            inside = true;
            changed.notify_all();
            changed.wait(guard, [&go] { return go; });
            got.append(bytes, len);
        });
        DSD_FPRINTF(stderr, "first\n");
        {
            std::unique_lock<std::mutex> guard(lock);
            changed.wait(guard, [&inside] { return inside; });
        }
        for (size_t sent = 0; sent < 2U * ConsoleCapture::kMostWaiting; sent += line.size()) {
            DSD_FPRINTF(stderr, "%s", line.c_str());
        }
        const std::lock_guard<std::mutex> guard(lock);
        go = true;
        changed.notify_all();
    }
    check("stuck: bounded", got.size() <= ConsoleCapture::kMostWaiting + 200U);
    check("stuck: said once", count(got, "left out here") == 1);
}

/* A text that never fits, with nothing waiting: the gap is said all the same, and comes before what follows it. */
void
test_a_text_too_long() {
    std::string got;
    {
        const ConsoleCapture capture([&got](const char* bytes, size_t len) { got.append(bytes, len); });
        DSD_FPRINTF(stderr, "before\n");
        const std::string line(ConsoleCapture::kMostWaiting + 1U, 'x');
        DSD_FPRINTF(stderr, "%s", line.c_str());
    }
    check("too long: said", got == "before\n\n(some decoder output was left out here)\n");
}

} // namespace

int
main() {
    test_text();
    test_threads();
    test_a_stuck_sink();
    test_a_text_too_long();
    if (g_failures == 0) {
        DSD_FPRINTF(stdout, "GUI_CONSOLE_CAPTURE: all passed\n");
    }
    return g_failures == 0 ? 0 : 1;
}
