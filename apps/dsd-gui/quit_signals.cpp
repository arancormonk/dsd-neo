// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "quit_signals.h"

#include <dsd-neo/platform/platform.h>

#if DSD_PLATFORM_WIN_NATIVE

bool
dsd_gui::watch_quit_signals(QObject* owner, std::function<void(int number)> onSignal) {
    (void)owner;
    (void)onSignal;
    return true;
}

#else

#include <QObject>
#include <QSocketNotifier>
#include <cerrno>
#include <cstdint>
#include <dsd-neo/runtime/decode_clock.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#include <utility>

namespace {

// Written by the handler, so plain and set before it is installed. Both ends live as long as the process.
int g_signal_pipe[2] = {-1, -1};

extern "C" void
note_quit_signal(int number) {
    const int saved = errno;
    const char byte = static_cast<char>(number);
    ssize_t written = 0;
    // Any other failure is a full pipe, which already holds a signal the UI has yet to read.
    do {
        written = write(g_signal_pipe[1], &byte, 1);
    } while (written < 0 && errno == EINTR);
    errno = saved;
}

bool
keep_private(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 && fcntl(fd, F_SETFL, O_NONBLOCK) == 0;
}

bool
catch_signal(int number) {
    struct sigaction current;
    if (sigaction(number, nullptr, &current) != 0) {
        return false;
    }
    if (current.sa_handler == SIG_IGN) {
        return true;
    }
    struct sigaction action = {};
    action.sa_handler = note_quit_signal;
    action.sa_flags = SA_RESTART;
    return sigemptyset(&action.sa_mask) == 0 && sigaction(number, &action, nullptr) == 0;
}

} // namespace

bool
dsd_gui::watch_quit_signals(QObject* owner, std::function<void(int number)> onSignal) {
    if (g_signal_pipe[0] >= 0 || pipe(g_signal_pipe) != 0) {
        return false;
    }
    if (!keep_private(g_signal_pipe[0]) || !keep_private(g_signal_pipe[1])) {
        return false;
    }
    auto* notifier = new QSocketNotifier(g_signal_pipe[0], QSocketNotifier::Read, owner);
    QObject::connect(notifier, &QSocketNotifier::activated, owner,
                     [call = std::move(onSignal), last = char(0), since = uint64_t(0)]() mutable {
                         char byte = 0;
                         while (read(g_signal_pipe[0], &byte, 1) == 1) {
                             const uint64_t now = dsd_realtime_mono_ms();
                             if (byte == last && now - since < dsd_gui::kOneSignalMs) {
                                 continue;
                             }
                             last = byte;
                             since = now;
                             call(byte);
                         }
                     });
    const bool interrupt = catch_signal(SIGINT);
    const bool terminate = catch_signal(SIGTERM);
    const bool hangup = catch_signal(SIGHUP);
    return interrupt && terminate && hangup;
}

#endif
