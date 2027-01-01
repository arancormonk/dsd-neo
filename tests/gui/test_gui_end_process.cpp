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
#endif

#include "end_process.h"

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

/* The child: its main thread is in the middle of something when another one ends the process. */
int
run_child() {
    static const Goodbye goodbye;
    static std::mutex busy;
    const std::lock_guard<std::mutex> held(busy);
    std::thread([] {
        say(ask_for_the_end() ? "ends" : "not asked");
        dsd_gui::end_process(kCode);
    }).detach();
    dsd_sleep_ns(kLongNs);
    return 1;
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    if (QCoreApplication::arguments().contains(QStringLiteral("--child"))) {
        return run_child();
    }
    QProcess child;
    child.setProcessChannelMode(QProcess::ForwardedErrorChannel);
    child.start(QCoreApplication::applicationFilePath(), QStringList{QStringLiteral("--child")});
    const bool ended = child.waitForFinished(30000);
    const QByteArray said = child.readAllStandardOutput().trimmed();
    const bool right =
        ended && child.exitStatus() == QProcess::NormalExit && child.exitCode() == kCode && said == "ends";
    if (!right) {
        qWarning("FAIL: ended %d, code %d, said \"%s\"", ended ? 1 : 0, child.exitCode(), said.constData());
        return 1;
    }
    qInfo("GUI_END_PROCESS: all passed");
    return 0;
}
