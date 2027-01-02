// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The whole window, built to work on a library that the programs share (DSD_APP_LIBRARY in apps/dsd-gui/main.cpp).
 * Arguments: the program and the case.
 */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QList>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtLogging>
#include <initializer_list>

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

/* The program in folders below @p root alone. */
void
set_up(QProcess& program, const QString& root) {
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    for (const char* name : {"HOME", "XDG_RUNTIME_DIR"}) {
        environment.insert(QString::fromLatin1(name), root);
    }
    environment.insert(QStringLiteral("XDG_DATA_HOME"), root + QStringLiteral("/data"));
    // Where dsd_user_config_default_path() has its folder "dsd-neo", on Windows too.
    for (const char* name : {"XDG_CONFIG_HOME", "APPDATA", "LOCALAPPDATA"}) {
        environment.insert(QString::fromLatin1(name), root + QStringLiteral("/config"));
    }
    environment.insert(QStringLiteral("XDG_CACHE_HOME"), root + QStringLiteral("/cache"));
    environment.remove(QStringLiteral("DSD_NEO_CONFIG"));
    program.setProcessEnvironment(environment);
    program.setProcessChannelMode(QProcess::ForwardedChannels);
}

/* A self-test has folders of its own and touches no library. */
void
test_self_test(const QString& path, const QString& root) {
    QProcess program;
    set_up(program, root);
    program.start(path, {QStringLiteral("--self-test")});
    check("self-test: passes",
          program.waitForFinished(90000) && program.exitStatus() == QProcess::NormalExit && program.exitCode() == 0);
    check("self-test: no library", !QFileInfo::exists(root + QStringLiteral("/config/dsd-neo/library"))
                                       && !QFileInfo::exists(root + QStringLiteral("/data/dsd-neo/DSD-neo")));
}

/* Whether a second start finds the first one's window and ends. On a busy computer the window can need longer than the
   second start waits; that one then says so in a window of its own, which nobody closes here, and another one is started. */
bool
answers(const QString& path, const QString& root) {
    for (int i = 0; i < 4; i++) {
        QProcess second;
        set_up(second, root);
        second.start(path, QStringList());
        if (second.waitForFinished(20000)) {
            return second.exitStatus() == QProcess::NormalExit && second.exitCode() == 0;
        }
        second.kill();
        (void)second.waitForFinished(10000);
    }
    return false;
}

/* An ordinary start makes the library of the window's own lists, opens on it and ends as it is told. */
void
test_start(const QString& path, const QString& root) {
    const QString data = root + QStringLiteral("/data/dsd-neo/DSD-neo");
    QFile store(data + QStringLiteral("/saved_systems.json"));
    check("start: set up", QDir().mkpath(data) && store.open(QIODevice::WriteOnly)
                               && store.write(R"([{"name":"Here","uid":"0a0b0c0d-0000-4000-8000-000000000001"}])") > 0);
    store.close();
    QProcess program;
    set_up(program, root);
    program.start(path, QStringList());
    check("start: runs", program.waitForStarted(10000));
    const QString lock = root + QStringLiteral("/config/dsd-neo/window.socket");
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 60000 && program.state() != QProcess::NotRunning && !QFileInfo::exists(lock)) {
        (void)program.waitForFinished(50);
    }
    check("start: the window is there", answers(path, root));
    QFile systems(root + QStringLiteral("/config/dsd-neo/library/saved_systems.json"));
    check("start: the library has the window's system",
          systems.open(QIODevice::ReadOnly) && systems.readAll().contains("Here"));
    check("start: it goes on", program.state() == QProcess::Running);
    program.terminate();
    check("start: ends",
          program.waitForFinished(30000) && program.exitStatus() == QProcess::NormalExit && program.exitCode() == 0);
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    const QTemporaryDir root;
    const QStringList arguments = QCoreApplication::arguments();
    if (!root.isValid() || arguments.size() != 3) {
        return 1;
    }
    if (arguments.at(2) == QStringLiteral("start")) {
        test_start(arguments.at(1), root.path());
    } else {
        test_self_test(arguments.at(1), root.path());
    }
    return g_failures == 0 ? 0 : 1;
}
