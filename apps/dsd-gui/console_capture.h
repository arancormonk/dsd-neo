// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The decoder's text in Diagnostics: what it prints beside the log's messages, which have their own way there.
 */

#ifndef DSD_NEO_APPS_DSD_GUI_CONSOLE_CAPTURE_H_
#define DSD_NEO_APPS_DSD_GUI_CONSOLE_CAPTURE_H_

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace dsd_gui {

/**
 * Hands what the process prints (dsd_console_set_tap()) to a sink on a thread of its own. The threads that print only add
 * to a buffer, so neither the sink's locks nor its speed reach the decoder. Printed text still goes to stderr as before.
 * One at a time in a process.
 */
class ConsoleCapture {
  public:
    using Sink = std::function<void(const char* bytes, size_t len)>;

    /** The most text that waits for the sink; more is left out and said so. */
    static constexpr size_t kMostWaiting = size_t{1024} * 1024;

    explicit ConsoleCapture(Sink sink);
    /** Hands over what is waiting, then ends. */
    ~ConsoleCapture();
    ConsoleCapture(const ConsoleCapture&) = delete;
    ConsoleCapture& operator=(const ConsoleCapture&) = delete;

    /** @brief What the destructor does, now: the sink has had everything when this returns, and gets no more. */
    void stop();

  private:
    static void printed(const char* bytes, size_t len, void* self);
    void add(const char* bytes, size_t len);
    void handOver();

    Sink m_sink;
    std::mutex m_lock; // held for a copy at most, never over the sink
    std::condition_variable m_wake;
    std::string m_waiting;
    bool m_leftOut = false;
    bool m_ending = false;
    std::thread m_thread;
};

} // namespace dsd_gui

#endif /* DSD_NEO_APPS_DSD_GUI_CONSOLE_CAPTURE_H_ */
