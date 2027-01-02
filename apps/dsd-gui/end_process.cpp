// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "end_process.h"

#include <QThread>
#include <chrono>
#include <cstdlib>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/log.h>
#include <future>
#include <memory>
#include <system_error>
#include <thread>
#include <utility>

#if DSD_PLATFORM_WIN_NATIVE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

/* One try, and nobody left to tell when it fails. It waits for a reader that has stopped to read. */
void
write_to_stderr(const std::string& text) {
#if DSD_PLATFORM_WIN_NATIVE
    DWORD written = 0;
    (void)WriteFile(GetStdHandle(STD_ERROR_HANDLE), text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
#else
    [[maybe_unused]] const auto written = write(STDERR_FILENO, text.data(), text.size());
#endif
}

/* write_to_stderr() on a thread of its own, which is left behind after a moment: no reader holds up the end. */
void
tell(const std::string& text) {
    constexpr std::chrono::seconds kMoment(1);
    try {
        const auto told = std::make_shared<std::promise<void>>();
        const std::future<void> done = told->get_future();
        std::thread([told, text] {
            write_to_stderr(text);
            told->set_value();
        }).detach();
        (void)done.wait_for(kMoment);
    } catch (const std::system_error&) {
        return; // no thread to tell it with
    }
}

} // namespace

void
dsd_gui::end_process(int code) {
#if DSD_PLATFORM_WIN_NATIVE
    // _Exit() stops the other threads wherever they are and then has every library clean up, which can crash, or wait for
    // good, on what one of them was in the middle of.
    (void)TerminateProcess(GetCurrentProcess(), static_cast<UINT>(code));
#endif
    std::_Exit(code);
}

void
dsd_gui::end_within(int ms, int code, std::string word) {
    try {
        std::thread([ms, code, text = std::move(word)] {
            QThread::msleep(static_cast<unsigned long>(ms));
            if (!text.empty()) {
                tell(text);
            }
            end_process(code);
        }).detach();
    } catch (const std::system_error&) {
        LOG_WARN("No thread to end the app with, should it hang.\n"); // it closes as it would have
    }
}
