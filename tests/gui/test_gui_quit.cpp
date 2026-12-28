// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief How the desktop window closes (apps/dsd-gui/quit_coordinator.h, quit_signals.h): what each step waits for.
 */

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QtGlobal>
#include <dsd-neo/platform/platform.h>
#include <functional>
#include <signal.h>

#include "quit_coordinator.h"
#include "quit_signals.h"

using dsd_gui::QuitCoordinator;
using dsd_gui::QuitSteps;
using Taking = QuitCoordinator::Taking;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

/* An app whose session and files end when the test says so; every step it is asked for, in order. */
struct FakeApp {
    bool sessionRuns = true;
    bool filesBusy = false;
    bool endsInTime = false;
    QStringList asked;

    QuitSteps
    steps() {
        QuitSteps steps;
        steps.refuseStarts = [this] { asked << "refuse"; };
        steps.stopSession = [this](bool byUser) { asked << (byUser ? "stop" : "stop, uploads first"); };
        steps.sessionRuns = [this] { return sessionRuns; };
        steps.waitForEnd = [this](int) {
            asked << "wait";
            sessionRuns = sessionRuns && !endsInTime;
            return !sessionRuns;
        };
        steps.settle = [this] { asked << "settle"; };
        steps.waitForSaves = [this](int) { asked << "save"; };
        steps.filesBusy = [this] { return filesBusy; };
        steps.quit = [this] { asked << "quit"; };
        steps.endWithin = [this](int) { asked << "limit"; };
        steps.endNow = [this] { asked << "now"; };
        return steps;
    }
};

bool
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > 10000) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10);
    }
    return true;
}

/* Long enough for several looks. */
void
let_it_look() {
    QElapsedTimer timer;
    timer.start();
    (void)wait_until([&timer] { return timer.elapsed() > qint64{5} * QuitCoordinator::kPollMs; });
}

void
test_each_step_waits() {
    FakeApp app;
    app.filesBusy = true;
    QuitCoordinator quit(app.steps());
    check("not asked", quit.taking() == Taking::NotAsked);
    check("asked", quit.request() && quit.taking() == Taking::AMoment);
    check("asked again", quit.request());
    let_it_look();
    check("waits for the session", app.asked == QStringList({"refuse", "stop"}));
    app.sessionRuns = false;
    let_it_look();
    check("saves once, then waits for the files", app.asked == QStringList({"refuse", "stop", "settle"}));
    app.filesBusy = false;
    check("quits", wait_until([&app] { return app.asked.contains("quit"); }));
    let_it_look();
    check("once", app.asked == QStringList({"refuse", "stop", "settle", "quit"}));
}

void
test_too_long() {
    FakeApp app;
    QuitCoordinator quit(app.steps(), 100);
    quit.quitNow();
    check("slow: nothing to hurry before a request", app.asked.isEmpty());
    (void)quit.request();
    check("slow: says so", wait_until([&quit] { return quit.taking() == Taking::TooLong; }));
    quit.keepWaiting();
    check("slow: waits on", quit.taking() == Taking::AMoment && !app.asked.contains("quit"));
    check("slow: says so again", wait_until([&quit] { return quit.taking() == Taking::TooLong; }));
    quit.quitNow();
    quit.quitNow();
    check("slow: saves what there is and goes",
          app.asked == QStringList({"refuse", "stop", "limit", "settle", "save", "now"}));
}

/* "Close now" while only a file is waited for: the save is not made twice. */
void
test_now_after_the_save() {
    FakeApp app;
    app.sessionRuns = false;
    app.filesBusy = true;
    QuitCoordinator quit(app.steps());
    (void)quit.request();
    check("late: saved", wait_until([&app] { return app.asked.contains("settle"); }));
    quit.quitNow();
    check("late: once", app.asked == QStringList({"refuse", "stop", "settle", "limit", "save", "now"}));
}

void
test_a_second_signal() {
    FakeApp app;
    QuitCoordinator quit(app.steps());
    quit.requestOrQuitNow(false);
    check("signal: asks", app.asked == QStringList({"refuse", "stop, uploads first", "settle"}));
    quit.requestOrQuitNow(false);
    check("signal: the second goes",
          app.asked == QStringList({"refuse", "stop, uploads first", "settle", "limit", "settle", "save", "now"}));
}

/* The desktop's own end cannot wait for the event loop: all is saved when the call returns. */
void
test_the_desktop_session_ends() {
    FakeApp app;
    app.endsInTime = true;
    QuitCoordinator quit(app.steps());
    quit.endOfDesktopSession();
    check("logout: saved at once",
          app.asked == QStringList({"refuse", "stop, uploads first", "settle", "wait", "settle", "save"}));

    FakeApp stuck;
    QuitCoordinator slow(stuck.steps());
    slow.endOfDesktopSession();
    check("logout: a session that does not end is not waited for, what there is is saved",
          stuck.asked == QStringList({"refuse", "stop, uploads first", "settle", "wait", "settle", "save"}));
    stuck.asked.clear();
    stuck.sessionRuns = false;
    let_it_look();
    check("logout: the app is leaving by itself, and is not asked to", stuck.asked.isEmpty());
}

/* A logout announced and called off: saved, and the app goes on. */
void
test_a_logout_called_off() {
    FakeApp app;
    QuitCoordinator quit(app.steps());
    quit.saveNow();
    let_it_look();
    check("called off: saved, no more",
          app.asked == QStringList({"settle", "save"}) && quit.taking() == Taking::NotAsked);
    app.sessionRuns = false;
    (void)quit.request();
    check("called off: closes later", wait_until([&app] { return app.asked.contains("quit"); }));
    app.asked.clear();
    quit.endOfDesktopSession();
    check("called off: nothing after the end", app.asked.isEmpty());
}

/* A step that brings about "Close now": the app leaves once. */
void
test_a_step_that_hurries() {
    FakeApp app;
    QuitCoordinator* self = nullptr;
    QuitSteps steps = app.steps();
    steps.sessionRuns = [&self] {
        self->quitNow();
        return false;
    };
    QuitCoordinator quit(steps);
    self = &quit;
    (void)quit.request();
    check("hurry: leaves", wait_until([&app] { return app.asked.contains("now"); }));
    let_it_look();
    check("hurry: once", app.asked == QStringList({"refuse", "stop", "limit", "settle", "save", "now"}));
}

#if !DSD_PLATFORM_WIN_NATIVE
void
test_signals() {
    signal(SIGHUP, SIG_IGN); // as nohup leaves it
    signal(SIGINT, SIG_DFL); // a shell starts a background program with it ignored
    signal(SIGTERM, SIG_DFL);
    QObject owner;
    int calls = 0;
    int last = 0;
    check("signals: watched", dsd_gui::watch_quit_signals(&owner, [&calls, &last](int number) {
              calls++;
              last = number;
          }));
    check("signals: once per process", !dsd_gui::watch_quit_signals(&owner, [](int) {}));
    raise(SIGHUP);
    raise(SIGTERM);
    check("signals: never in the handler", calls == 0);
    check("signals: SIGTERM", wait_until([&calls] { return calls == 1; }) && last == SIGTERM);
    raise(SIGINT);
    raise(SIGINT); // a terminal's one Ctrl+C, by itself and passed on
    check("signals: SIGINT", wait_until([&calls] { return calls == 2; }) && last == SIGINT);
    QElapsedTimer later;
    later.start();
    (void)wait_until([&later] { return later.elapsed() > static_cast<qint64>(dsd_gui::kOneSignalMs) + 100; });
    check("signals: twice at once is one", calls == 2);
    raise(SIGINT);
    check("signals: a second one later is a second", wait_until([&calls] { return calls == 3; }));
    // By when they came, however late the app gets to them.
    raise(SIGTERM);
    QThread::msleep(static_cast<unsigned long>(dsd_gui::kOneSignalMs) + 100);
    raise(SIGTERM);
    check("signals: two while the app was busy are two", wait_until([&calls] { return calls == 5; }));
    let_it_look();
    check("signals: an ignored SIGHUP stays ignored", calls == 5 && last == SIGTERM);
}
#endif

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    test_each_step_waits();
    test_too_long();
    test_now_after_the_save();
    test_a_second_signal();
    test_the_desktop_session_ends();
    test_a_logout_called_off();
    test_a_step_that_hurries();
#if !DSD_PLATFORM_WIN_NATIVE
    test_signals();
#endif
    if (g_failures == 0) {
        qInfo("GUI_QUIT: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
