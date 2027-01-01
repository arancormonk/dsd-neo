// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the UI sees of the desktop window's sessions (apps/dsd-gui/decoder_host_desktop.h), over the real engine.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QMap>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QThread>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <QtGlobal>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dsd-neo/app_control/commands.h>
#include <dsd-neo/app_control/snapshot.h>
#include <dsd-neo/core/opts.h>
#include <dsd-neo/core/opts_fwd.h>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/runtime/input_failure.h>
#include <functional>
#include <string>
#include <type_traits>
#include <utility>

#ifdef __linux__
#include <sys/resource.h>
#include <unistd.h>
#endif

#include "../test_support/qt_library_start.h"
#include "../test_support/qt_test_paths.h"
#include "decoder_host.h"
#include "decoder_host_desktop.h"
#include "engine_run.h"
#include "gui_test_ports.h"

using dsd_gui::DecoderHostDesktop;
using Host = dsd_qt::DecoderHost;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

constexpr int kWaitMs = 20000;

/* Runs the event loop until @p done, which only what the host posts or a poll brings about. */
bool
wait_until(const std::function<bool()>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done()) {
        if (timer.elapsed() > kWaitMs) {
            return false;
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 10);
    }
    return true;
}

/* Waits for the session's own thread, with no event handled: the UI hears nothing of it. */
bool
unseen(const DecoderHostDesktop& host, const std::function<bool(const dsd_gui::RunStatus&)>& done) {
    QElapsedTimer timer;
    timer.start();
    while (!done(host.runForTest())) {
        if (timer.elapsed() > kWaitMs) {
            return false;
        }
        QThread::msleep(5);
    }
    return true;
}

QStringList
endless() {
    return {"--frontend", "none", "-i", QString::fromStdString(dsd_test_endless_udp_input()), "-o", "null", "-fa"};
}

QStringList
absent_file(const QTemporaryDir& dir) {
    return {"--frontend", "none", "-i", dir.filePath("absent.wav"), "-o", "null", "-fa"};
}

/* The states the UI is told of, in order. */
struct Seen {
    explicit Seen(DecoderHostDesktop& host) {
        QObject::connect(&host, &Host::sessionStateChanged, &host,
                         [this, &host] { states.append(host.sessionState()); });
        QObject::connect(&host, &Host::runningChanged, &host, [this] { runningChanges++; });
    }

    QList<Host::SessionState> states;
    int runningChanges = 0;
};

void
test_a_session_the_user_stops() {
    DecoderHostDesktop host;
    const Seen seen(host);
    check("idle at first", host.sessionState() == Host::Idle && !host.isRunning() && !host.engineBusy());
    check("starts", host.start(endless()));
    check("starting at once", host.sessionState() == Host::Starting && !host.isRunning() && host.engineBusy());
    check("a second start is refused", !host.start(endless()));
    check("comes to run", wait_until([&host] {
              host.refresh();
              return host.sessionState() == Host::Running;
          }));
    host.stop();
    check("stopping, or over already", host.sessionState() == Host::Stopping || host.sessionState() == Host::Idle);
    check("ends with no poll: the thread says so", wait_until([&host] { return host.sessionState() == Host::Idle; }));
    check("nothing runs", !host.isRunning() && !host.engineBusy());
    check("the user's end", host.terminalReason() == 2 && host.inputFailureKind() == DSD_INPUT_FAILURE_NONE);
    check("in order",
          seen.states == QList<Host::SessionState>({Host::Starting, Host::Running, Host::Stopping, Host::Idle})
              || seen.states == QList<Host::SessionState>({Host::Starting, Host::Running, Host::Idle}));
    check("running went up and down once", seen.runningChanges == 2);
}

void
test_a_stop_right_after_the_start() {
    DecoderHostDesktop host;
    for (int i = 0; i < 20; i++) {
        check("starts again", host.start(endless()));
        host.stop();
        check("ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
        check("as stopped", host.terminalReason() == 2);
    }
}

void
test_a_failure(const QTemporaryDir& dir) {
    DecoderHostDesktop host;
    check("failure: starts", host.start(absent_file(dir)));
    check("failure: fails", wait_until([&host] { return host.sessionState() == Host::Failed; }));
    check("failure: says why", host.inputFailureKind() == DSD_INPUT_FAILURE_FILE && !host.failureText().isEmpty());
    check("failure: nothing runs", !host.isRunning() && !host.engineBusy());
    host.dismissFailure();
    check("failure: dismissed", host.sessionState() == Host::Idle && host.failureText().isEmpty()
                                    && host.inputFailureKind() == DSD_INPUT_FAILURE_NONE);
    check("failure: a start after one", host.start(absent_file(dir)));
    check("failure: fails again", wait_until([&host] { return host.sessionState() == Host::Failed; }));
    check("failure: a start clears it",
          host.start(endless()) && host.failureText().isEmpty() && host.inputFailureKind() == DSD_INPUT_FAILURE_NONE);
    host.stop();
    check("failure: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}

/* A session that runs and ends before the UI looks again: every step is still told, in order. */
void
test_a_session_nobody_looks_at() {
    DecoderHostDesktop host;
    const Seen seen(host);
    QObject::connect(&host, &Host::statusTextChanged, &host, &DecoderHostDesktop::refresh);
    check("short: starts", host.start(endless()));
    check("short: runs", unseen(host, [](const dsd_gui::RunStatus& run) { return run.ran; }));
    host.stop();
    check("short: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
    check("short: in order", seen.states.value(0) == Host::Starting && seen.states.contains(Host::Running)
                                 && seen.states.last() == Host::Idle);

    // Stopped by what hears that it runs, which has waited for the end by then.
    QObject::connect(&host, &Host::sessionStateChanged, &host, [&host] {
        if (host.sessionState() == Host::Running) {
            host.stop();
            (void)host.waitForEnd(20000);
        }
    });
    check("short: starts again", host.start(endless()));
    check("short: a stop on hearing it runs", wait_until([&host] {
              host.refresh();
              return host.sessionState() == Host::Idle;
          }));
    check("short: as the user's", host.terminalReason() == 2 && !host.engineBusy());
}

/* A failure the record has no kind for says the decoder's own error, and one of an earlier session is not said again. */
void
test_a_failure_says_the_error() {
    DecoderHostDesktop host;
    // A sound file that cannot be made: its folder is not there.
    check("error: starts", host.start({"--frontend", "none", "-i", QString::fromStdString(dsd_test_endless_udp_input()),
                                       "-o", "/no/such/device", "-fa", "-w", "/no/such/folder/out.wav"}));
    check("error: fails", wait_until([&host] {
              host.refresh();
              return host.sessionState() == Host::Failed || host.sessionState() == Host::Running;
          }));
    check("error: says it",
          host.sessionState() == Host::Failed && host.failureText().contains(QStringLiteral("error: ")));
    qInfo("%s", qPrintable(host.failureText()));
    host.stop();
    check("error: over", wait_until([&host] { return !host.engineBusy(); }));
    check("error: another start", host.start(endless()) && host.failureText().isEmpty());
    host.stop();
    check("error: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}

/* A start the UI makes on hearing of the end finds the way free. */
void
test_a_start_on_the_end() {
    DecoderHostDesktop host;
    int restarts = 0;
    bool refused = false;
    QObject::connect(&host, &Host::sessionStateChanged, &host, [&] {
        if (host.sessionState() == Host::Idle && restarts < 3) {
            restarts++;
            refused = !host.start(endless()) || refused;
            host.stop();
        }
    });
    check("restart: the first", host.start(endless()));
    host.stop();
    check("restart: three more", wait_until([&] { return restarts == 3 && host.sessionState() == Host::Idle; }));
    check("restart: none refused", !refused);
}

/* A start made on the first word of an end, the result, is the session the host then stands for. */
void
test_a_start_on_the_result(const QTemporaryDir& dir) {
    DecoderHostDesktop host;
    bool restarted = false;
    QObject::connect(&host, &Host::runResultChanged, &host, [&] {
        if (host.inputFailureKind() == DSD_INPUT_FAILURE_FILE && !restarted) {
            restarted = host.start(endless());
        }
    });
    check("result: starts", host.start(absent_file(dir)));
    check("result: the next is taken", wait_until([&restarted] { return restarted; }));
    check("result: it is the state", wait_until([&host] { return host.sessionState() == Host::Starting; })
                                         && host.inputFailureKind() == DSD_INPUT_FAILURE_NONE);
    check("result: it runs", wait_until([&host] {
              host.refresh();
              return host.sessionState() == Host::Running;
          }));
    host.stop();
    check("result: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}

/* Retry, as Main.qml does it: stop what failed, and start from Idle. */
void
test_a_retry(const QTemporaryDir& dir) {
    DecoderHostDesktop host;
    check("retry: starts", host.start(absent_file(dir)));
    check("retry: fails", wait_until([&host] { return host.sessionState() == Host::Failed; }));
    host.stop();
    check("retry: idle", host.sessionState() == Host::Idle && host.failureText().isEmpty());
    check("retry: starts again", host.start(endless()));
    host.stop();
    check("retry: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}

/* A slot that refreshes on the status hears of each state once. */
void
test_a_refresh_on_the_status() {
    DecoderHostDesktop host;
    int texts = 0;
    int states = 0;
    QObject::connect(&host, &Host::statusTextChanged, &host, [&] {
        texts++;
        if (texts < 100) {
            host.refresh();
        }
    });
    QObject::connect(&host, &Host::sessionStateChanged, &host, [&states] { states++; });
    check("status: starts", host.start(endless()));
    check("status: runs", wait_until([&host] {
              host.refresh();
              return host.sessionState() == Host::Running;
          }));
    host.stop();
    check("status: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
    check("status: once each", texts <= 4 && states == texts);
}

/* A failure dismissed on the first word of it: the UI still hears that nothing runs. */
void
test_a_failure_dismissed_at_once(const QTemporaryDir& dir) {
    DecoderHostDesktop host;
    bool told = false;
    Host::SessionState state = Host::Idle;
    QObject::connect(&host, &Host::runningChanged, &host, [&] { told = host.isRunning(); });
    QObject::connect(&host, &Host::sessionStateChanged, &host, [&] { state = host.sessionState(); });
    QObject::connect(&host, &Host::runResultChanged, &host, [&host] { host.dismissFailure(); });
    check("dismissed: starts", host.start(absent_file(dir)));
    check("dismissed: over", wait_until([&host] { return !host.engineBusy(); }));
    check("dismissed: told", !told && state == Host::Idle && host.sessionState() == Host::Idle);
}

/* The host deleted by what hears of an end that a new start brings to light. */
void
test_the_host_goes_in_a_start(const QTemporaryDir& dir) {
    auto* host = new DecoderHostDesktop;
    const QPointer<DecoderHostDesktop> there(host);
    QObject::connect(host, &Host::runResultChanged, [host] { delete host; });
    check("start: the first", host->start(absent_file(dir)));
    check("start: it fails",
          unseen(*host, [](const dsd_gui::RunStatus& run) { return run.phase == dsd_gui::RunPhase::Ended; }));
    check("start: none on what is gone", there != nullptr && !host->start(endless()) && there == nullptr);
}

/* Two hear of the end and the first starts again on it: the second still hears of every state, in order. */
void
test_a_restart_before_all_have_heard() {
    DecoderHostDesktop host;
    bool again = false;
    QObject::connect(&host, &Host::sessionStateChanged, &host, [&] {
        if (host.sessionState() == Host::Idle && !again) {
            again = host.start(endless());
            host.stop();
        }
    });
    const Seen seen(host);
    check("two hear: starts", host.start(endless()));
    host.stop();
    check("two hear: both over",
          wait_until([&] { return again && host.sessionState() == Host::Idle && !host.engineBusy(); }));
    check("two hear: each end", seen.states.count(Host::Idle) == 2 && seen.states.count(Host::Starting) == 2
                                    && seen.states.first() == Host::Starting && seen.states.last() == Host::Idle);
}

/* A session over before the UI looked, a slot that refreshes and another that starts again: the new session is left be. */
void
test_a_restart_inside_a_refresh() {
    DecoderHostDesktop host;
    bool again = false;
    QObject::connect(&host, &Host::statusTextChanged, &host, &DecoderHostDesktop::refresh);
    QObject::connect(&host, &Host::sessionStateChanged, &host, [&] {
        if (host.sessionState() == Host::Idle && !again) {
            again = host.start(endless());
        }
    });
    check("inside: starts", host.start(endless()));
    check("inside: runs unseen", unseen(host, [](const dsd_gui::RunStatus& run) { return run.ran; }));
    host.stop();
    check("inside: over unseen, and the next runs", wait_until([&] {
              host.refresh();
              return again && host.sessionState() == Host::Running;
          }));
    host.stop();
    check("inside: ends", wait_until([&host] { return host.sessionState() == Host::Idle && !host.engineBusy(); }));
}

/* A failed start tried again on the first word of the failure: every text told in the end is the new session's. */
void
test_a_retry_on_the_status(const QTemporaryDir& dir) {
    DecoderHostDesktop host;
    QString text;
    bool retried = false;
    QObject::connect(&host, &Host::statusTextChanged, &host, [&] { text = host.statusText(); });
    QObject::connect(&host, &Host::statusTextChanged, &host, [&] {
        if (host.sessionState() == Host::Failed && !retried) {
            retried = host.start(endless());
        }
    });
    check("retry on text: starts", host.start(absent_file(dir)));
    check("retry on text: tried again", wait_until([&retried] { return retried; }));
    check("retry on text: told", text == host.statusText() && host.engineBusy());
    host.stop();
    check("retry on text: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}

/* Whoever hears of a change may delete the host. */
void
test_the_host_goes_in_a_slot() {
    for (const auto last : {Host::Starting, Host::Running}) {
        auto* host = new DecoderHostDesktop;
        const QPointer<DecoderHostDesktop> there(host);
        QObject::connect(host, &Host::sessionStateChanged, [host, last] {
            if (host->sessionState() == last) {
                delete host;
            }
        });
        (void)host->start(endless());
        check("deleted in a slot", wait_until([&there] {
                  if (there != nullptr) {
                      there->refresh();
                  }
                  return there == nullptr;
              }));
    }
}

#ifdef __linux__
/* The system gives no thread: the start fails, says so, and the next one is free. */
void
test_no_thread() {
    rlimit before = {};
    if (geteuid() == 0 || getrlimit(RLIMIT_NPROC, &before) != 0) {
        return; // root has no such limit
    }
    DecoderHostDesktop host;
    rlimit none = before;
    none.rlim_cur = 0;
    check("no thread: set up", setrlimit(RLIMIT_NPROC, &none) == 0);
    const bool started = host.start(endless());
    check("no thread: put back", setrlimit(RLIMIT_NPROC, &before) == 0);
    check("no thread: said", !started && !host.engineBusy() && host.sessionState() == Host::Failed
                                 && host.failureText().contains(QStringLiteral("no thread")));
    check("no thread: the next start", host.start(endless()));
    host.stop();
    check("no thread: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}
#endif

void
test_closing() {
    DecoderHostDesktop host;
    check("closing: with no one to ask", !host.quitApp());
    check("closing: a session runs", host.start(endless()));
    host.refuseStarts();
    check("closing: it is left to its stop", host.engineBusy());
    host.stop();
    check("closing: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
    check("closing: nothing starts", !host.start(endless()) && host.sessionState() == Host::Idle);
}

/* What the recording store hands over for the file at @p path. */
QVariantMap
selection_of(const QString& path) {
    dsd_file_identity_t file{};
    FILE* fp = dsd_fopen_existing_regular_file(path.toUtf8().constData(), "rb");
    check("save: the recording is there", fp != nullptr && dsd_file_stream_identity(fp, &file) == 0);
    if (fp != nullptr) {
        (void)fclose(fp);
    }
    return {{QStringLiteral("selection"), 7},
            {QStringLiteral("paths"), QStringList{path}},
            {QStringLiteral("sizes"), QVariantList{static_cast<qint64>(file.size)}},
            {QStringLiteral("mtimeSecs"), QVariantList{static_cast<qint64>(file.mtime_s)}},
            {QStringLiteral("mtimeNanos"), QVariantList{static_cast<int>(file.mtime_ns)}}};
}

/* A recording of @p sound at @p path. */
void
make_recording(const QString& path, const QByteArray& sound) {
    FILE* fp = dsd_fopen_private(path.toUtf8().constData(), "wb");
    const auto size = static_cast<size_t>(sound.size());
    check("save: recording made", fp != nullptr && fwrite(sound.constData(), 1, size, fp) == size);
    if (fp != nullptr) {
        check("save: recording closed", fclose(fp) == 0);
    }
}

/* A recording is saved on a thread of its own: the call returns before it is, and the end comes through the event loop. */
void
test_a_recording_is_saved(const QTemporaryDir& dir) {
    const QString path = dir.filePath(QStringLiteral("call.wav"));
    const QByteArray sound(3000000, 'x');
    make_recording(path, sound);
    const QVariantMap selection = selection_of(path);
    const auto saved = [](const QString& at) {
        QFile copy(at);
        return copy.open(QIODevice::ReadOnly) ? copy.readAll() : QByteArray();
    };

    DecoderHostDesktop host;
    QList<int> results;
    QObject::connect(&host, &Host::recordingTransferFinished, &host,
                     [&results](int, int result, int) { results.append(result); });
    const QString copy = dir.filePath(QStringLiteral("copy.wav"));
    const QString reference = QUrl::fromLocalFile(copy).toString();
    check("save: begins", host.saveRecording(selection, reference));
    check("save: is told of later", host.recordingTransferActive() && results.isEmpty());
    check("save: one at a time", !host.saveRecording(selection, reference));
    check("save: ends", wait_until([&results] { return results.size() == 2; }));
    check("save: the second was refused, the first done",
          results.contains(Host::TransferBusy) && results.contains(Host::TransferDone));
    check("save: nothing runs after it", !host.recordingTransferActive());
    check("save: all of it is there", saved(copy) == sound);

    results.clear();
    QFile file(path);
    check("save: a changed recording begins", file.open(QIODevice::Append) && file.write("y") == 1);
    file.close();
    const QString other = dir.filePath(QStringLiteral("other.wav"));
    check("save: like any", host.saveRecording(selection, QUrl::fromLocalFile(other).toString()));
    check("save: and ends as changed", wait_until([&results] { return !results.isEmpty(); })
                                           && results == QList<int>{Host::TransferChanged} && !QFile::exists(other));
}

/* A save the user cancels, and one the teardown aborts, stop: no file is kept, and the next save is free or refused. */
void
test_a_save_is_stopped(const QTemporaryDir& dir) {
    const QString path = dir.filePath(QStringLiteral("stopped.wav"));
    make_recording(path, QByteArray(60000000, 'w'));
    const QVariantMap selection = selection_of(path);
    const QString copy = dir.filePath(QStringLiteral("stopped-copy.wav"));
    const QString reference = QUrl::fromLocalFile(copy).toString();
    DecoderHostDesktop host;
    QList<int> results;
    QObject::connect(&host, &Host::recordingTransferFinished, &host,
                     [&results](int, int result, int) { results.append(result); });
    host.cancelRecordingTransfer(); // nothing runs: nothing to stop later either
    {
        // From what hears that it began: before its thread is there, so it always stops.
        QObject scope;
        QObject::connect(&host, &Host::recordingTransferChanged, &scope, [&host] {
            if (host.recordingTransferActive()) {
                host.cancelRecordingTransfer();
            }
        });
        check("stopped: begins", host.saveRecording(selection, reference));
        check("stopped: as cancelled", wait_until([&results] { return !results.isEmpty(); })
                                           && results == QList<int>{Host::TransferCancelled} && !QFile::exists(copy));
    }
    // While it runs: stopped, or done before the word arrived, and the file says the same.
    results.clear();
    check("stopped, running: begins", host.saveRecording(selection, reference));
    host.cancelRecordingTransfer();
    check("stopped, running: ends", wait_until([&results] { return !results.isEmpty(); }));
    check("stopped, running: as the file is",
          results == QList<int>{QFile::exists(copy) ? Host::TransferDone : Host::TransferCancelled});
    (void)QFile::remove(copy);
    results.clear();
    check("stopped: the next one begins", host.saveRecording(selection, reference));
    check("stopped: and is done", wait_until([&results] { return !results.isEmpty(); })
                                      && results == QList<int>{Host::TransferDone} && QFile::remove(copy));
    results.clear();
    check("aborted: begins", host.saveRecording(selection, reference));
    host.abortDocumentTransfers();
    check("aborted: ends", wait_until([&results] { return !results.isEmpty(); }));
    check("aborted: as the file is",
          results == QList<int>{QFile::exists(copy) ? Host::TransferDone : Host::TransferFailed});
    check("aborted: none begins after it", !host.saveRecording(selection, reference));
}

#ifdef __linux__
/* The system gives no thread: the save fails at once, and the window can close. */
void
test_no_thread_for_a_save(const QTemporaryDir& dir) {
    rlimit before = {};
    if (geteuid() == 0 || getrlimit(RLIMIT_NPROC, &before) != 0) {
        return; // root has no such limit
    }
    const QString path = dir.filePath(QStringLiteral("threadless.wav"));
    make_recording(path, QByteArray(1000, 'v'));
    const QVariantMap selection = selection_of(path);
    DecoderHostDesktop host;
    rlimit none = before;
    none.rlim_cur = 0;
    check("no save thread: set up", setrlimit(RLIMIT_NPROC, &none) == 0);
    const bool began = host.saveRecording(
        selection, QUrl::fromLocalFile(dir.filePath(QStringLiteral("threadless-copy.wav"))).toString());
    check("no save thread: put back", setrlimit(RLIMIT_NPROC, &before) == 0);
    check("no save thread: said", !began && !host.recordingTransferActive());
}
#endif

/* The host goes with a recording being saved: it waits for it, and the file is whole or not there. */
void
test_the_host_goes_in_a_save(const QTemporaryDir& dir) {
    const QString path = dir.filePath(QStringLiteral("long.wav"));
    const QByteArray sound(20000000, 'z');
    make_recording(path, sound);
    const QString copy = dir.filePath(QStringLiteral("long-copy.wav"));
    {
        DecoderHostDesktop host;
        check("save, gone: begins", host.saveRecording(selection_of(path), QUrl::fromLocalFile(copy).toString()));
    }
    QCoreApplication::processEvents(); // its end, told to nobody
    check("save, gone: whole or not there", !QFile::exists(copy) || QFileInfo(copy).size() == sound.size());
}

/* The host goes with a session running: it ends it and waits. */
void
test_the_host_goes_first() {
    for (int i = 0; i < 5; i++) {
        DecoderHostDesktop host;
        check("gone: starts", host.start(endless()));
        if (i % 2 == 0) {
            check("gone: runs", wait_until([&host] {
                      host.refresh();
                      return host.sessionState() == Host::Running;
                  }));
        }
    }
}

/* The user's config file, whose session writes a file of its own: who has read it is known by that. */
struct ConfigFile {
    explicit ConfigFile(const QTemporaryDir& dir)
        : path(dir.filePath("config.ini")), marker(dir.filePath("mine.wav")),
          text("# mine\n[input]\nsource = \"udp\"\nudp_addr = \"127.0.0.1\"\nudp_port = "
               + QByteArray::number(udp_port()) + "\n[mode]\ndecode = \"analog\"\n[recording]\nstatic_wav = \""
               + marker.toUtf8() + "\"\n[output]\nbackend = \"null\"\n[profile.car]\nmode.decode = \"dmr\"\n") {
        QFile file(path);
        check("config: set up", file.open(QIODevice::WriteOnly) && file.write(text) == text.size());
        file.close();
        check("config: a look", dsd_path_file_mark(path.toUtf8().constData(), &before) == 0);
    }

    static int
    udp_port() {
        return QString::fromStdString(dsd_test_endless_udp_input()).section(QLatin1Char(':'), -1).toInt();
    }

    bool
    is_as_it_was() const {
        dsd_file_mark_t now = {};
        QFile file(path);
        return dsd_path_file_mark(path.toUtf8().constData(), &now) == 0 && dsd_file_mark_same(&before, &now) == 1
               && file.open(QIODevice::ReadOnly) && file.readAll() == text;
    }

    /* Whether a session read it, since the last call. */
    bool
    was_read() const {
        return QFile::remove(marker);
    }

    const QString path;
    const QString marker;
    const QByteArray text;
    dsd_file_mark_t before = {};
};

/* Changes what a save of the config would write, and sees that the session has it. Its sound goes where the file says. */
void
change_a_setting() {
    const auto warns_at = [](double db) {
        const dsd_opts* const opts = dsd_app_get_latest_opts_snapshot();
        return opts != nullptr && std::fabs(opts->input_warn_db - db) < 0.001;
    };
    check("config: a setting as it was", wait_until([&] { return warns_at(-40.0); }));
    check("config: its output", std::strcmp(dsd_app_get_latest_opts_snapshot()->audio_out_dev, "null") == 0);
    check("config: a setting is changed", dsd_app_command_set_double(DSD_APP_CMD_INPUT_WARN_DB_SET, -52.0) >= 0);
    check("config: the session has it", wait_until([&] { return warns_at(-52.0); }));
}

void
run_and_stop(DecoderHostDesktop& host, const std::function<void()>& meanwhile = {}) {
    check("config: runs", wait_until([&host] {
                              host.refresh();
                              return host.sessionState() == Host::Running || host.sessionState() == Host::Failed;
                          }) && host.sessionState() == Host::Running);
    if (meanwhile) {
        meanwhile();
    }
    host.stop();
    check("config: ends", wait_until([&host] { return host.sessionState() == Host::Idle; }));
}

/* On the window's own lists a start is what it was: DSD_NEO_CONFIG's file is read. On the library it has no part in one. */
void
test_a_start_beside_a_config(const QTemporaryDir& dir, bool on_library) {
    const ConfigFile config(dir);
    check("config: named", dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", config.path.toUtf8().constData()) == 0);
    DecoderHostDesktop host;
    check("config: another start", host.start(endless()));
    run_and_stop(host);
    check("config: only a typed start reads it", config.was_read() == !on_library);
    check("config: nothing is saved into it", !on_library || config.is_as_it_was());
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
}

/* The file starts as it is and stays so, and the start after it has nothing of it. */
void
test_a_start_of_a_config(const QTemporaryDir& dir) {
    const ConfigFile config(dir);
    check("config: named", dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", config.path.toUtf8().constData()) == 0);
    DecoderHostDesktop host;
    for (const char* const profile : {"", "car"}) {
        check("config: starts", host.startConfig(config.path.toStdString(), profile));
        check("config: one at a time", !host.startConfig(config.path.toStdString(), profile));
        run_and_stop(host, change_a_setting);
        check("config: it was read and not written", config.was_read() && config.is_as_it_was());
        check("config: another start after it", host.start(endless()));
        run_and_stop(host);
        check("config: nothing of it is in that", !config.was_read() && config.is_as_it_was());
    }
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);

    check("config: gone", QFile::remove(config.path) && host.startConfig(config.path.toStdString(), ""));
    check("config: refused", wait_until([&host] { return host.sessionState() == Host::Failed; }));
    check("config: with the reason", host.failureText().contains(QLatin1String("the file is not there")));
    check("config: none is made", !QFileInfo::exists(config.path));
}

} // namespace

int
main(int argc, char** argv) {
    // The caller's settings file: the decoder saves into it what a session ran with.
    (void)dsd_env_set(DSD_ENV_LAYER_HOST, "DSD_NEO_CONFIG", nullptr);
    const QGuiApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("gui-host-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    const QTemporaryDir dir;
    if (!dir.isValid()) {
        return 1;
    }
    if (argc == 2) {
        const QString shared = dir.filePath("config");
        const int end = dsd_test_library_or_end(dir.path(), shared);
        if (end >= 0) {
            return end;
        }
        test_a_start_beside_a_config(dir, true);
        test_a_start_of_a_config(dir);
        dsd_test_leave_library(shared);
        return g_failures == 0 ? 0 : 1;
    }
    test_a_start_beside_a_config(dir, false);
    test_a_session_the_user_stops();
    test_a_stop_right_after_the_start();
    test_a_failure(dir);
    test_a_session_nobody_looks_at();
    test_a_failure_says_the_error();
    test_a_start_on_the_end();
    test_a_start_on_the_result(dir);
    test_a_retry(dir);
    test_a_refresh_on_the_status();
    test_a_restart_before_all_have_heard();
    test_a_restart_inside_a_refresh();
    test_a_retry_on_the_status(dir);
    test_a_failure_dismissed_at_once(dir);
    test_the_host_goes_in_a_start(dir);
    test_the_host_goes_in_a_slot();
#ifdef __linux__
    test_no_thread();
#endif
    test_closing();
    test_the_host_goes_first();
    test_a_recording_is_saved(dir);
    test_a_save_is_stopped(dir);
#ifdef __linux__
    test_no_thread_for_a_save(dir);
#endif
    test_the_host_goes_in_a_save(dir);
    if (g_failures == 0) {
        qInfo("GUI_DECODER_HOST: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
