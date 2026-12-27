// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "single_instance.h"

#include <QCryptographicHash>
#include <QDeadlineTimer>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLocalSocket>
#include <QLockFile>
#include <QStandardPaths>
#include <QThread>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/log.h>
#include <utility>

#if DSD_PLATFORM_WIN_NATIVE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace dsd_gui {

namespace {

constexpr int kAnswerMs = 1000;
constexpr int kRetryMs = 100;
/* A request is one short line; a peer that sends more, or nothing, is dropped. */
constexpr qint64 kLongestLine = 256;

QByteArray
digest(const QByteArray& text) {
    return QCryptographicHash::hash(text, QCryptographicHash::Sha256).toHex().left(24);
}

/* Where the holder listens. A socket's path has little room (104 bytes on macOS), which a long temp folder uses up: then
   the next place is taken, by every start alike. */
QString
server_name(const QString& key) {
    const QString name = QStringLiteral("dsd-neo-") + key;
#if DSD_PLATFORM_WIN_NATIVE
    return name;
#else
    constexpr qsizetype kRoom = 90; // Qt binds in a folder of its own beside it first
    for (const QString& dir : {QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation), QDir::tempPath()}) {
        const QString path = dir + QLatin1Char('/') + name;
        if (!dir.isEmpty() && QFile::encodeName(path).size() <= kRoom) {
            return path;
        }
    }
    return QStringLiteral("/tmp/") + name;
#endif
}

/* The holder may take the foreground, which Windows grants only from the process the user has just started. */
void
let_come_forward(const QLockFile& lock) {
#if DSD_PLATFORM_WIN_NATIVE
    qint64 pid = 0;
    QString host;
    QString app;
    if (lock.getLockInfo(&pid, &host, &app)) {
        (void)AllowSetForegroundWindow(static_cast<DWORD>(pid));
    }
#else
    (void)lock;
#endif
}

} // namespace

QByteArray
place_of_start() {
    QByteArray text;
#if DSD_PLATFORM_WIN_NATIVE
    DWORD session = 0;
    (void)ProcessIdToSessionId(GetCurrentProcessId(), &session);
    text += QByteArray::number(static_cast<qulonglong>(session));
#else
    text += dsd_env_value("WAYLAND_DISPLAY").c_str();
    text += '\n';
    text += dsd_env_value("DISPLAY").c_str();
#endif
    const QString config = QString::fromLocal8Bit(dsd_env_value("DSD_NEO_CONFIG").c_str());
    text += '\n' + (config.isEmpty() ? QByteArray() : QFileInfo(config).absoluteFilePath().toUtf8());
    return digest(text);
}

SingleInstance::SingleInstance(QString dataRoot, QByteArray setting, QObject* parent)
    : QObject(parent), m_root(std::move(dataRoot)), m_setting(std::move(setting)) {
    connect(&m_server, &QLocalServer::newConnection, this, [this] {
        while (QLocalSocket* socket = m_server.nextPendingConnection()) {
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QLocalSocket::readyRead, this, [this, socket] { answer(socket); });
            answer(socket);
        }
    });
}

SingleInstance::~SingleInstance() {
    m_server.close(); // before the lock goes: the next holder makes the same name
}

SingleInstance::Claim
SingleInstance::claim(int waitMs) {
    if (!QDir().mkpath(m_root)) {
        return Claim::NoStores;
    }
    const QString root = QFileInfo(m_root).canonicalFilePath();
    m_name = server_name(QString::fromLatin1(digest(root.toUtf8())));
    m_lock = std::make_unique<QLockFile>(root + QStringLiteral("/window.lock"));
    m_lock->setStaleLockTime(0); // however old, a lock is its process's while that runs

    const QDeadlineTimer deadline(waitMs);
    for (;;) {
        if (m_lock->tryLock(0)) {
            listen();
            return Claim::Owner;
        }
        if (m_lock->error() != QLockFile::LockFailedError) {
            return Claim::NoStores;
        }
        let_come_forward(*m_lock);
        const QByteArray said = ask();
        if (said == "raised") {
            return Claim::Raised;
        }
        if (said == "elsewhere" || deadline.hasExpired()) {
            return Claim::Elsewhere;
        }
        QThread::msleep(kRetryMs); // it is closing, or not listening yet
    }
}

void
SingleInstance::setClosing(std::function<bool()> closing) {
    m_closing = std::move(closing);
}

void
SingleInstance::listen() {
    m_server.setSocketOptions(QLocalServer::UserAccessOption);
    (void)QLocalServer::removeServer(m_name); // left by a holder that crashed: the lock says there is none now
    if (!m_server.listen(m_name)) {
        LOG_WARN("A second start cannot bring this window forward: %s\n", qPrintable(m_server.errorString()));
    }
}

void
SingleInstance::answer(QLocalSocket* socket) {
    if (!socket->canReadLine()) {
        if (socket->bytesAvailable() > kLongestLine) {
            socket->abort();
        }
        return;
    }
    const QByteArray setting = socket->readLine(kLongestLine).trimmed();
    const bool closing = m_closing && m_closing();
    const bool same = setting == m_setting;
    socket->write(closing ? "closing\n" : same ? "raised\n" : "elsewhere\n");
    socket->flush();
    socket->disconnectFromServer();
    if (same && !closing) {
        Q_EMIT raiseRequested();
    }
}

/* The holder's answer, or nothing when none came in time. */
QByteArray
SingleInstance::ask() const {
    QLocalSocket socket;
    socket.connectToServer(m_name);
    if (!socket.waitForConnected(kAnswerMs)) {
        return {};
    }
    socket.write(m_setting + '\n');
    socket.flush();
    while (!socket.canReadLine()) {
        if (!socket.waitForReadyRead(kAnswerMs)) {
            return {};
        }
    }
    return socket.readLine(kLongestLine).trimmed();
}

} // namespace dsd_gui
