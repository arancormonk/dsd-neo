// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief One window per user's data (apps/dsd-gui/single_instance.h), with real processes: this program starts itself.
 */

#include <QByteArray>
#include <QChar>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QList>
#include <QLocalServer>
#include <QLocalSocket>
#include <QLockFile>
#include <QObject>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QtLogging>
#include <atomic>
#include <dsd-neo/platform/platform.h>
#include <memory>
#include <stdio.h>
#include <thread>
#include <vector>

#if !DSD_PLATFORM_WIN_NATIVE
#include <sys/stat.h>
#endif

#include "single_instance.h"

using dsd_gui::SingleInstance;
using Claim = SingleInstance::Claim;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

/* The child: claims @p root, says how that went, and as the owner stays until its input closes. "close" makes it answer
   as a window that is closing. */
int
run_child(const QStringList& args) {
    SingleInstance instance(args.at(2).split(QLatin1Char('|')), args.at(3).toUtf8());
    bool closing = false;
    instance.setClosing([&closing] { return closing; });
    QObject::connect(&instance, &SingleInstance::raiseRequested, [] {
        puts("asked");
        fflush(stdout);
    });
    const Claim claim = instance.claim(args.at(4).toInt());
    static const char* const names[] = {"owner", "raised", "elsewhere", "starting", "nostores"};
    puts(names[static_cast<int>(claim)]);
    fflush(stdout);
    if (claim != Claim::Owner) {
        return 0;
    }
    closing = args.at(5) == QStringLiteral("closing");
    // A closing owner leaves by itself; any other when it is ended.
    QTimer::singleShot(closing ? 1500 : 60000, QCoreApplication::instance(), &QCoreApplication::quit);
    return QCoreApplication::exec();
}

using Child = std::unique_ptr<QProcess>;

Child
start(const QString& root, const char* setting, int waitMs = 10000, const char* mode = "open",
      const QString& runtime = QString()) {
    auto child = std::make_unique<QProcess>();
    if (!runtime.isEmpty()) {
        QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
        environment.insert(QStringLiteral("XDG_RUNTIME_DIR"), runtime);
        child->setProcessEnvironment(environment);
    }
    child->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    child->start(QCoreApplication::applicationFilePath(),
                 {QStringLiteral("--child"), root, QString::fromLatin1(setting), QString::number(waitMs),
                  QString::fromLatin1(mode)});
    return child;
}

QByteArray
line_of(const Child& child) {
    QElapsedTimer timer;
    timer.start();
    while (!child->canReadLine() && timer.elapsed() < 20000) {
        if (!child->waitForReadyRead(200) && child->state() == QProcess::NotRunning && !child->canReadLine()) {
            return "gone";
        }
    }
    return child->readLine().trimmed();
}

void
end(const Child& child) {
    child->kill();
    check("a child ends", child->waitForFinished(10000));
}

void
test_the_second_brings_the_first_forward(const QString& root) {
    const Child first = start(root, "here");
    check("first: owner", line_of(first) == "owner");
    const Child second = start(root, "here");
    check("second: raised", line_of(second) == "raised");
    check("second: the first is asked", line_of(first) == "asked");
    const Child other = start(root, "there");
    check("other place: elsewhere", line_of(other) == "elsewhere");
    (void)second->waitForFinished(10000);
    (void)other->waitForFinished(10000);
    end(first); // killed: it lets go of nothing itself
    const Child next = start(root, "here");
    check("after a crash: owner", line_of(next) == "owner");
    const Child again = start(root, "here");
    check("after a crash: it answers", line_of(again) == "raised");
    (void)again->waitForFinished(10000);
    end(next);
}

void
test_a_closing_owner_is_waited_for(const QString& root) {
    const Child first = start(root, "here", 10000, "closing");
    check("closing: owner", line_of(first) == "owner");
    const Child second = start(root, "here");
    check("closing: the second becomes the owner", line_of(second) == "owner");
    check("closing: the first has left", first->waitForFinished(10000));
    end(second);
}

/* All at once: one owner, and everyone else reaches it. */
void
test_a_race(const QString& root) {
    std::vector<Child> children;
    children.reserve(6);
    for (int i = 0; i < 6; i++) {
        children.push_back(start(root, "here"));
    }
    int owners = 0;
    int raised = 0;
    for (const Child& child : children) {
        const QByteArray said = line_of(child);
        owners += said == "owner" ? 1 : 0;
        // The owner may have said "asked" only after "owner", so the first line tells.
        raised += said == "raised" ? 1 : 0;
    }
    check("race: one owner", owners == 1);
    check("race: the others reach it", raised == 5);
    for (const Child& child : children) {
        if (child->state() != QProcess::NotRunning) {
            child->kill();
        }
        (void)child->waitForFinished(10000);
    }
}

/* Starts at once make the same folders, and one of them its lock, in between any two looks of another. None may take that
   for a folder that cannot be used. */
void
test_starts_at_once(const QString& root) {
    std::atomic<int> refused{0};
    const auto at_once = [&refused](const QString& folder, int looks) {
        std::vector<std::thread> starts;
        starts.reserve(4);
        for (int i = 0; i < 4; i++) {
            starts.emplace_back([&refused, folder, looks] {
                for (int k = 0; k < looks; k++) {
                    SingleInstance instance({folder}, "at once");
                    refused += instance.findPlacesForTest() ? 0 : 1;
                }
            });
        }
        return starts;
    };
    for (int i = 0; i < 200; i++) {
        for (std::thread& start : at_once(root + QStringLiteral("/%1/dsd-neo/data").arg(i), 1)) {
            start.join();
        }
    }
    check("at once: the folders", refused == 0);

    refused = 0;
    std::vector<std::thread> starts = at_once(root, 1000);
    for (int i = 0; i < 1000; i++) {
        QFile lock(root + QStringLiteral("/window.lock")); // made and gone again, as a holder does
        (void)lock.open(QIODevice::WriteOnly);
        lock.close();
        (void)lock.remove();
    }
    for (std::thread& start : starts) {
        start.join();
    }
    check("at once: the lock", refused == 0);
}

void
test_two_folders_are_two_apps(const QString& a, const QString& b) {
    const Child first = start(a, "here");
    const Child second = start(b, "here");
    check("two folders: two owners", line_of(first) == "owner" && line_of(second) == "owner");
    end(first);
    end(second);
}

/* What killed owners leave outside their folders goes with the next owner that ends well. */
void
tidy(const QString& root) {
    SingleInstance instance({root}, "tidy");
    check("tidy", instance.claim() == Claim::Owner);
}

/* Two starts whose environments name other runtime folders still meet. */
void
test_other_runtime_folders(const QString& root) {
    const Child first = start(root, "here", 10000, "open", QStringLiteral("/no/such/folder"));
    check("runtime: owner", line_of(first) == "owner");
    const Child second = start(root, "here");
    check("runtime: raised all the same", line_of(second) == "raised");
    (void)second->waitForFinished(10000);
    end(first);
    const Child third = start(root, "here", 10000, "open", QStringLiteral("/no/such/folder"));
    check("runtime: taken over", line_of(third) == "owner");
    end(third);
    const Child last = start(root, "here", 10000, "closing", QStringLiteral("/no/such/folder"));
    check("runtime: one that ends well", line_of(last) == "owner" && last->waitForFinished(10000));
}

#if !DSD_PLATFORM_WIN_NATIVE
/* A named pipe where the note goes, which nobody writes to or reads: it holds no start up. */
void
test_a_pipe_for_a_note(const QString& root) {
    check("pipe: folder", QDir().mkpath(root));
    const QByteArray note = QFile::encodeName(root + QStringLiteral("/window.socket"));
    check("pipe: made", mkfifo(note.constData(), S_IRUSR | S_IWUSR) == 0);
    const Child first = start(root, "here");
    check("pipe: owner", line_of(first) == "owner");
    check("pipe: replaced", QFileInfo(QFile::decodeName(note)).isFile());
    (void)QFile::remove(QFile::decodeName(note));
    check("pipe: made again", mkfifo(note.constData(), S_IRUSR | S_IWUSR) == 0);
    const Child second = start(root, "here");
    check("pipe: raised all the same", line_of(second) == "raised");
    (void)second->waitForFinished(10000);
    end(first);
    tidy(root);

    const QString other = root + QStringLiteral("/other");
    QFile file(other);
    check("link: its target", file.open(QIODevice::WriteOnly) && file.write("kept") == 4);
    file.close();
    check("link: made", QFile::link(other, QFile::decodeName(note)));
    {
        SingleInstance instance({root}, "link");
        check("link: owner", instance.claim() == Claim::Owner);
        check("link: replaced", !QFileInfo(QFile::decodeName(note)).isSymLink());
    }
    check("link: its target is as it was", file.open(QIODevice::ReadOnly) && file.readAll() == "kept");

    const QByteArray lock = QFile::encodeName(root + QStringLiteral("/window.lock"));
    check("pipe: for a lock", mkfifo(lock.constData(), S_IRUSR | S_IWUSR) == 0);
    SingleInstance refused({root}, "pipe");
    check("pipe: no lock of it", refused.claim() == Claim::NoStores);
}
#endif

/* Two data folders with one settings folder are one app: the settings have one writer too. */
void
test_a_shared_folder(const QString& a, const QString& b, const QString& shared) {
    const Child first = start(a + QLatin1Char('|') + shared, "here");
    check("shared: owner", line_of(first) == "owner");
    const Child second = start(b + QLatin1Char('|') + shared, "here");
    check("shared: the other start reaches it", line_of(second) == "raised");
    (void)second->waitForFinished(10000);
    // It let go of the folder it could have.
    const Child third = start(b, "here");
    check("shared: nothing is held by halves", line_of(third) == "owner");
    end(third);
    end(first);
}

/* Peers that say nothing, or never end their line, are dropped; a start beside them is answered. */
void
test_silent_peers(const QString& root) {
    SingleInstance instance({root}, "here");
    int asked = 0;
    QObject::connect(&instance, &SingleInstance::raiseRequested, [&asked] { asked++; });
    check("silent: owner", instance.claim() == Claim::Owner);
    QLocalSocket silent;
    QLocalSocket endless;
    silent.connectToServer(instance.nameForTest());
    endless.connectToServer(instance.nameForTest());
    check("silent: connect", silent.waitForConnected(5000) && endless.waitForConnected(5000));
    endless.write("no end");
    endless.flush();
    const Child beside = start(root, "here");
    QElapsedTimer timer;
    timer.start();
    const auto waiting = [&] {
        return beside->state() != QProcess::NotRunning || silent.state() != QLocalSocket::UnconnectedState
               || endless.state() != QLocalSocket::UnconnectedState;
    };
    while (waiting() && timer.elapsed() < 20000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 20);
    }
    check("silent: dropped", !waiting());
    check("silent: the start beside them is answered", beside->readAll().trimmed() == "raised" && asked == 1);
}

/* A holder that is busy, as with a start that takes long, answers nobody meanwhile. Who asked is told so. Its window comes
   forward once it is there, but on Windows, where a question goes with the one who asked. */
void
test_a_busy_holder(const QString& root) {
    SingleInstance instance({root}, "here");
    int asked = 0;
    QObject::connect(&instance, &SingleInstance::raiseRequested, [&asked] { asked++; });
    check("busy: owner", instance.claim() == Claim::Owner);
    const Child second = start(root, "here", 1500);
    check("busy: said", line_of(second) == "starting");
    (void)second->waitForFinished(10000);
    check("busy: nothing was heard yet", asked == 0);
#if !DSD_PLATFORM_WIN_NATIVE
    QElapsedTimer timer;
    timer.start();
    while (asked == 0 && timer.elapsed() < 10000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents, 20);
    }
    check("busy: then it is", asked > 0);
#endif
}

/* A holder that was asked and gave no answer is starting, also when a later try does not reach it: many who ask can
   leave no room for one more. Not so one that did answer, with @p answer, and cannot be reached afterwards. */
void
test_a_holder_out_of_reach(const QString& root, const QByteArray& answer, const QByteArray& told) {
    check("reach: set up", QDir().mkpath(root));
    QLockFile lock(root + QStringLiteral("/window.lock"));
    lock.setStaleLockTime(0);
    QString name = QStringLiteral("dsd-neo-test-%1").arg(QCoreApplication::applicationPid());
#if !DSD_PLATFORM_WIN_NATIVE
    name.prepend(QStringLiteral("/tmp/")); // a socket's path has little room
#endif
    QFile note(root + QStringLiteral("/window.socket"));
    QLocalServer holder;
    check("reach: held",
          lock.tryLock(0) && note.open(QIODevice::WriteOnly) && note.write(name.toUtf8()) > 0 && holder.listen(name));
    note.close();
    const Child second = start(root, "here", 2500);
    check("reach: it asks", holder.waitForNewConnection(10000));
    QLocalSocket* const asks = holder.nextPendingConnection();
    holder.close(); // before the answer: nobody is to get through once more
    check("reach: answered", asks != nullptr
                                 && (answer.isEmpty()
                                     || (asks->waitForReadyRead(5000) && asks->write(answer) > 0
                                         && (asks->bytesToWrite() == 0 || asks->waitForBytesWritten(5000)))));
    check("reach: said", line_of(second) == told);
    (void)second->waitForFinished(10000);
}

/* A process killed while it made its lock leaves an empty one: taken over once it is old, never while it is new. */
void
test_an_empty_lock(const QString& root) {
    check("empty: set up", QDir().mkpath(root));
    QFile lock(root + QStringLiteral("/window.lock"));
    check("empty: made", lock.open(QIODevice::WriteOnly));
    lock.close();
    {
        SingleInstance fresh({root}, "here");
        check("empty: a new one is somebody's", fresh.claim(0) == Claim::Elsewhere);
    }
    check("empty: aged",
          lock.open(QIODevice::ReadWrite)
              && lock.setFileTime(QDateTime::currentDateTimeUtc().addSecs(-60), QFileDevice::FileModificationTime));
    lock.close();
    SingleInstance instance({root}, "here");
    check("empty: an old one is nobody's", instance.claim(5000) == Claim::Owner);
}

/* A window that crashed leaves its lock, and the system can give its number to the next one. */
void
test_a_lock_with_our_number(const QString& root) {
    check("number: set up", QDir().mkpath(root));
    const QString path = root + QStringLiteral("/window.lock");
    QByteArray text;
    {
        QLockFile lock(path);
        QFile file(path);
        check("number: locked", lock.tryLock(0) && file.open(QIODevice::ReadOnly));
        text = file.readAll();
        file.close();
        SingleInstance beside({root}, "here");
        check("number: one that is held stays so", beside.claim(700) == Claim::Elsewhere); // after several tries
    }
    {
        QByteArrayList lines = text.split('\n');
        check("number: has the machine", lines.size() > 2 && !lines.at(2).isEmpty());
        lines[2] = "another-machine";
        QFile theirs(path);
        check("number: another machine's", theirs.open(QIODevice::WriteOnly) && theirs.write(lines.join('\n')) > 0);
        theirs.close();
        SingleInstance beside({root}, "here");
        check("number: that one is not ours to take", beside.claim(700) == Claim::Elsewhere);
    }
    QFile left(path);
    check("number: left", !text.isEmpty() && left.open(QIODevice::WriteOnly) && left.write(text) == text.size());
    left.close();
    SingleInstance instance({root}, "here");
    check("number: taken over", instance.claim(5000) == Claim::Owner);
}

/* A folder that cannot be made. */
void
test_no_stores(const QString& root) {
    QFile file(root + QStringLiteral("/file"));
    check("no stores: set up", file.open(QIODevice::WriteOnly));
    file.close();
    SingleInstance instance({root, root + QStringLiteral("/file/below")}, "here");
    check("no stores: said", instance.claim(100) == Claim::NoStores);
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    if (QCoreApplication::arguments().value(1) == QStringLiteral("--child")) {
        return run_child(QCoreApplication::arguments());
    }
    const QTemporaryDir dir;
    if (!dir.isValid()) {
        return 1;
    }
    // Names a user folder can have.
    test_the_second_brings_the_first_forward(dir.filePath(QStringLiteral("D\u00e9v #1 50%/data")));
    test_a_closing_owner_is_waited_for(dir.filePath("b"));
    for (int i = 0; i < 3; i++) {
        test_a_race(dir.filePath(QStringLiteral("race%1").arg(i)));
    }
    test_starts_at_once(dir.filePath("l"));
    test_two_folders_are_two_apps(dir.filePath("c"), dir.filePath("d"));
    test_other_runtime_folders(dir.filePath("j"));
#if !DSD_PLATFORM_WIN_NATIVE
    test_a_pipe_for_a_note(dir.filePath("k"));
#endif
    test_a_shared_folder(dir.filePath("e"), dir.filePath("f"), dir.filePath("g"));
    test_silent_peers(dir.filePath("h"));
    test_a_busy_holder(dir.filePath("busy"));
    test_a_holder_out_of_reach(dir.filePath("reach"), "", "starting");
    test_a_holder_out_of_reach(dir.filePath("answered"), "closing\n", "elsewhere");
    test_an_empty_lock(dir.filePath("i"));
    test_a_lock_with_our_number(dir.filePath("number"));
    test_no_stores(dir.path());
    for (const QString& root : {QStringLiteral("D\u00e9v #1 50%/data"), QStringLiteral("b"), QStringLiteral("race0"),
                                QStringLiteral("race1"), QStringLiteral("race2"), QStringLiteral("c"),
                                QStringLiteral("d"), QStringLiteral("e"), QStringLiteral("f"), QStringLiteral("g")}) {
        tidy(dir.filePath(root));
    }
    if (g_failures == 0) {
        qInfo("GUI_SINGLE_INSTANCE: all passed");
    }
    return g_failures == 0 ? 0 : 1;
}
