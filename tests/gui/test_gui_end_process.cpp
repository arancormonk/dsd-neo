// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The end of the process while other threads run (apps/dsd-gui/end_process.h).
 */

#include <QByteArray>
#include <QCoreApplication>
#include <QList>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QtLogging>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/platform/timing.h>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <thread>

#if DSD_PLATFORM_WIN_NATIVE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "end_process.h"
#include "self_test.h"

namespace {

constexpr int kCode = 7;
constexpr uint64_t kLongNs = UINT64_C(60000000000);

void
say(const char* what) {
    puts(what);
    fflush(stdout);
}

struct Goodbye {
    Goodbye() = default;

    ~Goodbye() { say("destructor"); }

    Goodbye(const Goodbye&) = delete;
    Goodbye& operator=(const Goodbye&) = delete;
};

#if DSD_PLATFORM_WIN_NATIVE
void WINAPI
clean_up(void* slot) {
    (void)slot;
    say("library");
}
#endif

/* As a library asks Windows to be called when a thread or the process ends. */
bool
ask_for_the_end() {
#if DSD_PLATFORM_WIN_NATIVE
    static int there = 1;
    const DWORD slot = FlsAlloc(clean_up);
    return slot != FLS_OUT_OF_INDEXES && FlsSetValue(slot, &there) != 0;
#else
    return true;
#endif
}

/* Has stderr lead into a pipe that is full and that nobody reads. */
bool
fill_stderr() {
    char some[4096] = {0};
#if DSD_PLATFORM_WIN_NATIVE
    HANDLE in = nullptr;
    HANDLE out = nullptr;
    DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
    if (CreatePipe(&in, &out, nullptr, 0) == 0 || SetNamedPipeHandleState(out, &mode, nullptr, nullptr) == 0) {
        return false;
    }
    DWORD written = 0;
    while (WriteFile(out, some, sizeof some, &written, nullptr) != 0 && written > 0) {}
    while (WriteFile(out, some, 1, &written, nullptr) != 0 && written > 0) {}
    mode = PIPE_READMODE_BYTE | PIPE_WAIT;
    return SetNamedPipeHandleState(out, &mode, nullptr, nullptr) != 0 && SetStdHandle(STD_ERROR_HANDLE, out) != 0;
#else
    int ends[2] = {-1, -1};
    if (pipe(ends) != 0 || fcntl(ends[1], F_SETFL, O_NONBLOCK) != 0) {
        return false;
    }
    while (write(ends[1], some, sizeof some) > 0) {}
    while (write(ends[1], some, 1) > 0) {}
    return fcntl(ends[1], F_SETFL, 0) == 0 && dup2(ends[1], STDERR_FILENO) == STDERR_FILENO;
#endif
}

/* The child: its main thread is in the middle of something when another one ends the process. */
int
run_child(const QString& argument) {
    static const Goodbye goodbye;
    static std::mutex busy;
    const std::lock_guard<std::mutex> held(busy);
    if (argument == QStringLiteral("--unread")) {
        say(fill_stderr() ? "unread" : "no pipe");
        dsd_gui::self_test_closes_within(0);
    } else if (argument == QStringLiteral("--self-test")) {
        say("closes");
        dsd_gui::self_test_closes_within(1000);
    } else {
        std::thread([] {
            say(ask_for_the_end() ? "ends" : "not asked");
            dsd_gui::end_process(kCode);
        }).detach();
    }
    dsd_sleep_ns(kLongNs);
    return 1;
}

bool
ends_with(const char* argument, int code, const QByteArray& out, const QByteArray& err) {
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(), QStringList{QString::fromLatin1(argument)});
    const bool ended = child.waitForFinished(30000);
    const QByteArray said = child.readAllStandardOutput().trimmed();
    const QByteArray told = child.readAllStandardError();
    const bool right = ended && child.exitStatus() == QProcess::NormalExit && child.exitCode() == code && said == out
                       && told.contains(err);
    if (!right) {
        qWarning("FAIL: %s: ended %d, code %d, said \"%s\" and \"%s\"", argument, ended ? 1 : 0, child.exitCode(),
                 said.constData(), told.constData());
    }
    return right;
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    const QString argument = QCoreApplication::arguments().value(1);
    if (!argument.isEmpty()) {
        return run_child(argument);
    }
    const bool ended = ends_with("--child", kCode, "ends", "");
    const bool told =
        ends_with("--self-test", dsd_gui::kSelfTestHungClosing, "closes", "self-test: closing took longer than 1 s");
    const bool unread = ends_with("--unread", dsd_gui::kSelfTestHungClosing, "unread", "");
    if (!ended || !told || !unread) {
        return 1;
    }
    qInfo("GUI_END_PROCESS: all passed");
    return 0;
}
