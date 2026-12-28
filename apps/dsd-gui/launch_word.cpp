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
#include <climits>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace dsd_gui {

namespace {

/* The numbers after `--launched=`; none when there is no such argument or one of them is no number. */
QList<quint32>
handed_down(int argc, const char* const* argv) {
    const QByteArray option("--launched=");
    QList<quint32> numbers;
    for (int i = 1; i < argc; i++) {
        const QByteArray argument(argv[i]);
        if (!argument.startsWith(option)) {
            continue;
        }
        for (const QByteArray& part : argument.mid(option.size()).split(',')) {
            bool number = false;
            numbers.append(part.toUInt(&number));
            if (!number) {
                return {};
            }
        }
        break;
    }
    return numbers;
}

} // namespace

LaunchWord::LaunchWord(int argc, const char* const* argv) {
    const QList<quint32> handles = handed_down(argc, argv);
#ifdef _WIN32
    if (handles.size() != 2) {
        return;
    }
    const HANDLE pipe = ULongToHandle(handles.at(0));
    const HANDLE start = ULongToHandle(handles.at(1));
    if (GetFileType(pipe) == FILE_TYPE_PIPE && SetHandleInformation(pipe, HANDLE_FLAG_INHERIT, 0) != 0
        && SetHandleInformation(start, HANDLE_FLAG_INHERIT, 0) != 0) {
        m_pipe = reinterpret_cast<qintptr>(pipe);
        m_start = reinterpret_cast<qintptr>(start);
    }
#else
    if (handles.size() != 1 || handles.at(0) > static_cast<quint32>(INT_MAX)) {
        return;
    }
    const int fd = static_cast<int>(handles.at(0));
    struct stat about = {};
    if (fd > STDERR_FILENO && fstat(fd, &about) == 0 && S_ISFIFO(about.st_mode)
        && fcntl(fd, F_SETFD, FD_CLOEXEC) == 0) {
        m_pipe = fd;
    }
#endif
}

LaunchWord::~LaunchWord() { close(); }

bool
LaunchWord::say(const char* word) {
    if (!awaited()) {
        return true;
    }
    const QByteArray line = QByteArray(word) + '\n';
#ifdef _WIN32
    DWORD written = 0;
    const bool said = WriteFile(reinterpret_cast<HANDLE>(m_pipe), line.constData(), static_cast<DWORD>(line.size()),
                                &written, nullptr)
                      != 0;
#else
    // A line this short goes in one piece or not at all. SIGPIPE is ignored.
    ssize_t written = 0;
    do {
        written = write(static_cast<int>(m_pipe), line.constData(), static_cast<size_t>(line.size()));
    } while (written < 0 && errno == EINTR);
    const bool said = written == line.size();
#endif
    close();
    return said;
}

bool
LaunchWord::open() {
#ifdef _WIN32
    if (awaited() && WaitForSingleObject(reinterpret_cast<HANDLE>(m_start), 0) != WAIT_OBJECT_0) {
        return false;
    }
#endif
    return say("open");
}

void
LaunchWord::close() {
    if (!awaited()) {
        return;
    }
#ifdef _WIN32
    (void)CloseHandle(reinterpret_cast<HANDLE>(m_pipe));
    (void)CloseHandle(reinterpret_cast<HANDLE>(m_start));
    m_start = kNone;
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
