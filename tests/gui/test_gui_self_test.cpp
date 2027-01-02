// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The window's --self-test as a program: it draws and ends, and on Windows and macOS nothing of it is ever in
 * the user's own folders. Argument: the program.
 *
 * Its folders have its process id in their names, so only these are looked for, while it runs and afterwards. Nothing
 * else that is in the user's folders is looked at.
 */

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QList>
#include <QProcess>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QtGlobal>
#include <algorithm>
#include <qsystemdetection.h>
#include <qtenvironmentvariables.h>

#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
#include "qt_test_paths.h"
#endif

namespace {

constexpr int kLimitMs = 90000;

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

/* Where Qt puts the stores of an app with this one's names; its data comes first. */
QStringList
folders() {
    QStringList out;
    for (const auto place : {QStandardPaths::AppDataLocation, QStandardPaths::AppLocalDataLocation,
                             QStandardPaths::AppConfigLocation, QStandardPaths::CacheLocation}) {
        out.append(QStandardPaths::writableLocation(place));
    }
    return out;
}

bool
is_any_there(const QStringList& paths) {
    return std::any_of(paths.begin(), paths.end(), [](const QString& path) { return QFileInfo::exists(path); });
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    if (QCoreApplication::arguments().size() != 2) {
        return 1;
    }
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    // The user's folder, which the program finds and leaves, also where it is called as the app's organization is.
    const QString home = qEnvironmentVariable("XDG_DATA_HOME");
    check("the test's data folder is called dsd-neo", QFileInfo(home).fileName() == QStringLiteral("dsd-neo"));
    check("the test's data folder is made", QDir().mkpath(home));
#endif
    QProcess program;
    program.setProcessChannelMode(QProcess::ForwardedChannels);
    program.start(QCoreApplication::arguments().at(1), {QStringLiteral("--self-test")});
    if (!program.waitForStarted(kLimitMs)) {
        qWarning("FAIL: it does not start");
        return 1;
    }
    const QString pid = QString::number(program.processId());
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo"));
    QCoreApplication::setApplicationName(QStringLiteral("DSD-neo-self-test-") + pid);
    const QStringList of_user = folders(); // on Linux they are where the environment says
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
    QStandardPaths::setTestModeEnabled(true);
    const QStringList own = DsdTestQtStores::foldersOf(pid);
#else
    const QStringList& own = of_user;
#endif
    bool has_own = false;
    bool is_with_user = false;
    QElapsedTimer timer;
    timer.start();
    while (program.state() != QProcess::NotRunning && timer.elapsed() < kLimitMs) {
        has_own = has_own || is_any_there(own);
        is_with_user = is_with_user || (own != of_user && is_any_there(of_user));
        (void)program.waitForFinished(20);
    }
    check("passes", program.state() == QProcess::NotRunning && program.exitStatus() == QProcess::NormalExit
                        && program.exitCode() == 0);
    check("has folders of its own", has_own);
    check("nothing is in the user's folders", !is_with_user && (own == of_user || !is_any_there(of_user)));
    check("its data is removed", !QFileInfo::exists(own.first()));
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
    DsdTestQtStores::clear(own); // Windows lets its cache go once it has ended
#endif
    check("nothing is left", !is_any_there(own));
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    check("the user's folder is left alone", QFileInfo(home).isDir());
#endif
    return g_failures == 0 ? 0 : 1;
}
