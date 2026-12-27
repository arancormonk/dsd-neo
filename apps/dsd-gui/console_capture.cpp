// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "console_capture.h"

#include <dsd-neo/platform/console_line.h>
#include <utility>

namespace dsd_gui {

ConsoleCapture::ConsoleCapture(Sink sink) : m_sink(std::move(sink)), m_thread([this] { handOver(); }) {
    dsd_console_set_tap(&ConsoleCapture::printed, this);
}

ConsoleCapture::~ConsoleCapture() { stop(); }

void
ConsoleCapture::stop() {
    if (!m_thread.joinable()) {
        return;
    }
    dsd_console_set_tap(nullptr, nullptr); // no call comes after this one returns
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        m_ending = true;
    }
    m_wake.notify_one();
    m_thread.join();
}

void
ConsoleCapture::printed(const char* bytes, size_t len, void* self) {
    static_cast<ConsoleCapture*>(self)->add(bytes, len);
}

/* Under the console lock, so it only copies. Text that does not fit goes whole. */
void
ConsoleCapture::add(const char* bytes, size_t len) {
    {
        const std::lock_guard<std::mutex> guard(m_lock);
        // From the first text left out until the sink has caught up, all is: what follows a gap must not join what is before it.
        m_leftOut = m_leftOut || len > kMostWaiting - m_waiting.size();
        if (!m_leftOut) {
            m_waiting.append(bytes, len);
        }
    }
    m_wake.notify_one();
}

void
ConsoleCapture::handOver() {
    std::unique_lock<std::mutex> lock(m_lock);
    for (;;) {
        m_wake.wait(lock, [this] { return m_ending || m_leftOut || !m_waiting.empty(); });
        if (m_waiting.empty() && !m_leftOut) {
            return;
        }
        std::string text;
        text.swap(m_waiting);
        const bool leftOut = std::exchange(m_leftOut, false);
        lock.unlock();
        m_sink(text.data(), text.size());
        if (leftOut) {
            static const std::string note = "\n(some decoder output was left out here)\n";
            m_sink(note.data(), note.size());
        }
        lock.lock();
    }
}

} // namespace dsd_gui
