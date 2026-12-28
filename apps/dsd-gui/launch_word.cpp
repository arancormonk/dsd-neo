// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "launch_word.h"

#include <QByteArray>
#include <QLatin1String>
#include <QList>
#include <stddef.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace dsd_gui {

LaunchWord::LaunchWord(const QStringList& arguments) {
    const QLatin1String option("--launched=");
    for (const QString& argument : arguments.mid(1)) {
        bool number = false;
        const qulonglong pipe = argument.startsWith(option) ? argument.mid(option.size()).toULongLong(&number) : 0;
        if (!number || pipe > 0xFFFFFFFFULL) {
            continue;
        }
#ifdef _WIN32
        const HANDLE handle = ULongToHandle(static_cast<ULONG>(pipe));
        if (GetFileType(handle) == FILE_TYPE_PIPE && SetHandleInformation(handle, HANDLE_FLAG_INHERIT, 0) != 0) {
            m_pipe = reinterpret_cast<qintptr>(handle);
        }
#else
        const int fd = pipe > 2 && pipe <= 0x7FFFFFFFULL ? static_cast<int>(pipe) : -1;
        struct stat about = {};
        if (fd >= 0 && fstat(fd, &about) == 0 && S_ISFIFO(about.st_mode) && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0) {
            m_pipe = fd;
        }
#endif
        return;
    }
}

LaunchWord::~LaunchWord() { close(); }

void
LaunchWord::say(const char* word) {
    if (!awaited()) {
        return;
    }
    const QByteArray line = QByteArray(word) + '\n';
#ifdef _WIN32
    DWORD written = 0;
    (void)WriteFile(reinterpret_cast<HANDLE>(m_pipe), line.constData(), static_cast<DWORD>(line.size()), &written,
                    nullptr);
#else
    // A line this short goes in one piece or not at all. A dsd-neo that is gone hears nothing: SIGPIPE is ignored.
    while (write(static_cast<int>(m_pipe), line.constData(), static_cast<size_t>(line.size())) < 0 && errno == EINTR) {}
#endif
    close();
}

void
LaunchWord::close() {
    if (!awaited()) {
        return;
    }
#ifdef _WIN32
    (void)CloseHandle(reinterpret_cast<HANDLE>(m_pipe));
#else
    (void)::close(static_cast<int>(m_pipe));
#endif
    m_pipe = kNone;
}

bool
shows_windows(const QString& name) {
    return name != QLatin1String("offscreen") && name != QLatin1String("minimal")
           && name != QLatin1String("minimalegl");
}

} // namespace dsd_gui
