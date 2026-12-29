// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "notice_folder.h"

#include <QDir>
#include <QFileInfo>
#include <QLatin1String>
#include <initializer_list>

namespace dsd_gui {

QString
notice_folder(const QString& programFolder) {
    const QDir program(programFolder);
    for (const char* const place : {
#ifdef Q_OS_MACOS
             "../Resources/doc/dsd-neo", // inside the app, which can be moved without the folder it came in
#endif
             "../share/doc/dsd-neo",    // bin/ beside share/
             "../../share/doc/dsd-neo", // the AppImage keeps the window in a folder of its own under usr/
         }) {
        const QString folder = QDir::cleanPath(program.absoluteFilePath(QLatin1String(place)));
        if (QFileInfo(folder + QLatin1String("/notice-index.txt")).isFile()) {
            return folder;
        }
    }
    return {};
}

} // namespace dsd_gui
