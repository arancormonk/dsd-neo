// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/* DecoderHostDesktop::showInFolder(): what is asked of the system's own file manager. */

#include "decoder_host_desktop.h"

#include <QDesktopServices>
#include <QFileInfo>
#include <QLatin1Char>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QtGlobal>
#include <dsd-neo/core/managed_share.h>

#ifdef DSD_NEO_GUI_DBUS
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCall>
#include <QList>
#include <QObject>
#endif

#ifdef Q_OS_WIN
#include <QDir>
#include <windows.h>

#include <shlobj.h>
#endif

namespace dsd_gui {

bool
DecoderHostDesktop::showInFolderSupported() const {
    return dsd_managed_current_mode() == DSD_MANAGED_SHARED;
}

void
DecoderHostDesktop::showInFolder(const QString& path) {
    m_showRequest++; // what an earlier one is still to be told counts for nothing
    if (!QFileInfo::exists(path)) {
        reportRecordingsMissing({path});
    } else if (pickOutFile(path, m_showRequest)) {
        return;
    }
    openFolderOf(path);
}

void
DecoderHostDesktop::notPickedOut(const QString& path, quint64 request) {
    if (request == m_showRequest) {
        openFolderOf(path);
    }
}

void
DecoderHostDesktop::openFolderOf(const QString& path) {
    const QString folder = QFileInfo(path).absolutePath();
    // Whatever else is at that name would be opened with the program for it, or run.
    if (!QFileInfo(folder).isDir() || !openFolder(folder)) {
        Q_EMIT showInFolderFailed();
    }
}

bool
DecoderHostDesktop::revealOnMac(const QString& path) {
    // Shows it in the Finder and never opens it: a folder can be a program there.
    return startProgram(QStringLiteral("/usr/bin/open"), {QStringLiteral("-R"), path});
}

bool
DecoderHostDesktop::startProgram(const QString& program, const QStringList& arguments) {
    return QProcess::startDetached(program, arguments);
}

bool
DecoderHostDesktop::openFolder(const QString& folder) {
#ifdef Q_OS_MACOS
    return revealOnMac(folder);
#else
    // With the separator at its end it is a folder and nothing else: Windows would take "Explore" for an Explore.exe.
    return QDesktopServices::openUrl(QUrl::fromLocalFile(folder + QLatin1Char('/')));
#endif
}

#ifdef DSD_NEO_GUI_DBUS
QDBusMessage
DecoderHostDesktop::pickOutMessage(const QString& file) {
    const QString name = QStringLiteral("org.freedesktop.FileManager1");
    QDBusMessage message = QDBusMessage::createMethodCall(name, QStringLiteral("/org/freedesktop/FileManager1"), name,
                                                          QStringLiteral("ShowItems"));
    message << QStringList{QUrl::fromLocalFile(file).toString(QUrl::FullyEncoded)} << QString();
    return message;
}
#endif

bool
DecoderHostDesktop::pickOutFile(const QString& file, quint64 request) {
#if defined(DSD_NEO_GUI_DBUS)
    constexpr int kAnswerMs = 10000; // the bus may have to start the file manager first
    const QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        return false;
    }
    auto* const answer = new QDBusPendingCallWatcher(bus.asyncCall(pickOutMessage(file), kAnswerMs), this);
    connect(answer, &QDBusPendingCallWatcher::finished, this, [this, answer, file, request]() {
        answer->deleteLater();
        if (answer->isError()) {
            notPickedOut(file, request);
        }
    });
    return true;
#elif defined(Q_OS_WIN)
    (void)request;
    // COM is ready on this thread: Qt's window system needs it too.
    PIDLIST_ABSOLUTE item = ILCreateFromPathW(QDir::toNativeSeparators(file).toStdWString().c_str());
    const bool shown = item != nullptr && SUCCEEDED(SHOpenFolderAndSelectItems(item, 0, nullptr, 0));
    ILFree(item);
    return shown;
#elif defined(Q_OS_MACOS)
    (void)request;
    return revealOnMac(file);
#else
    (void)file;
    (void)request;
    return false;
#endif
}

} // namespace dsd_gui
