// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief Where the desktop window looks for its package's notices (apps/dsd-gui/notice_folder.h).
 */

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QIODevice>
#include <QString>
#include <QTemporaryDir>
#include <QtLogging>

#include "notice_folder.h"

using dsd_gui::notice_folder;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

bool
write_file(const QString& path) {
    QDir().mkpath(path.left(path.lastIndexOf(QLatin1Char('/'))));
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write("LICENSE\n") > 0;
}

/** A package whose window program is in @p program and whose notices, with their index, are in @p notices. */
void
check_package(const char* label, const QString& program, const QString& notices, bool found) {
    const QTemporaryDir dir;
    const QString root = QDir(dir.path()).canonicalPath();
    const QString folder = root + QLatin1Char('/') + notices;
    QDir().mkpath(root + QLatin1Char('/') + program);
    check("fixture", dir.isValid() && write_file(folder + QStringLiteral("/LICENSE")));
    const QString programFolder = root + QLatin1Char('/') + program;
    check("notices without an index are an installation's that carries no Qt", notice_folder(programFolder).isEmpty());
    check("fixture", write_file(folder + QStringLiteral("/notice-index.txt")));
    check(label, notice_folder(programFolder) == (found ? folder : QString()));
}

} // namespace

int
main() {
    check_package("the Windows zip and an installation", QStringLiteral("bin"), QStringLiteral("share/doc/dsd-neo"),
                  true);
    check_package("the AppImage", QStringLiteral("usr/gui/bin"), QStringLiteral("usr/share/doc/dsd-neo"), true);
    check_package("a folder with a space and letters of another script", QString::fromUtf8("Мои программы/bin"),
                  QString::fromUtf8("Мои программы/share/doc/dsd-neo"), true);
#ifdef Q_OS_MACOS
    constexpr bool kBundle = true;
#else
    constexpr bool kBundle = false;
#endif
    check_package("a macOS app", QStringLiteral("DSD-neo.app/Contents/MacOS"),
                  QStringLiteral("DSD-neo.app/Contents/Resources/doc/dsd-neo"), kBundle);
    check_package("another program's notices", QStringLiteral("bin"), QStringLiteral("share/doc/other"), false);
    return g_failures == 0 ? 0 : 1;
}
