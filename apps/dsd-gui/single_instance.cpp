// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

#include "single_instance.h"

#include <QChar>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QLocalSocket>
#include <QSaveFile>
#include <QSysInfo>
#include <QThread>
#include <QTimer>
#include <QtGlobal>
#include <algorithm>
#include <cstdint>
#include <dsd-neo/platform/env.h>
#include <dsd-neo/platform/file_compat.h>
#include <dsd-neo/platform/platform.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <dsd-neo/runtime/log.h>
#include <dsd-neo/runtime/path_policy.h>
#include <utility>

#include "platform_path.h"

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
constexpr int kRequestMs = 5000; // how long a second start may take to ask and to read its answer
constexpr int kRetryMs = 100;
/* A request is one short line; a peer that sends more, or nothing, is dropped. */
constexpr qint64 kLongestLine = 256;
constexpr qint64 kLongestNote = 4096;

QByteArray
digest(const QByteArray& text) {
    return QCryptographicHash::hash(text, QCryptographicHash::Sha256).toHex().left(24);
}

/* Where a holder listens, for it to note beside its lock (noted_name()). A socket's path has little room (104 bytes on
   macOS), which a long folder uses up. */
QString
server_name(const QString& key) {
    const QString name = QStringLiteral("dsd-neo-") + key;
#if DSD_PLATFORM_WIN_NATIVE
    return name;
#else
    constexpr qsizetype kRoom = 90; // Qt binds in a folder of its own beside it first
    // Not QStandardPaths' runtime folder: where there is none it makes one in the temp folder, and leaves it. Nor the temp
    // folder, which two starts can have set differently.
    const QString runtime = QFile::decodeName(dsd_env_value("XDG_RUNTIME_DIR").c_str());
    QString path = runtime + QLatin1Char('/') + name;
    if (QDir::isAbsolutePath(runtime) && QFileInfo(runtime).isDir() && QFile::encodeName(path).size() <= kRoom) {
        return path;
    }
    return QStringLiteral("/tmp/") + name;
#endif
}

/* The note beside @p lockPath of where its holder listens: another start can have other folders in its environment. */
QString
note_path(const QString& lockPath) {
    return lockPath.chopped(4) + QStringLiteral("socket"); // window.lock, window.socket
}

QString
noted_name(const QString& lockPath, const QString& otherwise) {
    QFile note(note_path(lockPath));
    // A named pipe there would wait for a writer.
    const bool readable = QFileInfo(note).isFile() && note.open(QIODevice::ReadOnly);
    const QString name = readable ? QString::fromUtf8(note.read(kLongestNote)) : QString();
    return name.isEmpty() ? otherwise : name;
}

/* Whether something is at @p path that is no file. One look: a holder makes its lock and takes it away meanwhile, and
   QFileInfo asks the system more than once, whatever it is asked. */
bool
is_no_file(const QString& path) {
    dsd_stat_t st = {};
    return dsd_stat_path(dsd_qt::platform_path(path).constData(), &st) == 0 && !dsd_stat_is_regular(&st);
}

/* What Qt calls this machine in a lock: on Windows without asking the network for it. */
QString
machine_name() {
#if DSD_PLATFORM_WIN_NATIVE
    return QString::fromUtf8(dsd_env_value("COMPUTERNAME").c_str());
#else
    return QSysInfo::machineHostName();
#endif
}

/* A process killed as it made its lock leaves one that names nobody, and one that crashed on this machine can have had the
   number this one has now, which to Qt is a process that runs. Only such a one goes by its age: Qt takes it away once it is that old, here
   ten seconds or at once, and no living process has it open or locked. */
void
take_over_unfinished(QLockFile& lock) {
    qint64 pid = 0;
    QString host;
    QString app;
    const bool named = lock.getLockInfo(&pid, &host, &app);
    const bool ours = named && pid == QCoreApplication::applicationPid() && host == machine_name();
    lock.setStaleLockTime(!named ? 10000 : ours ? 1 : 0);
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
    const QByteArray wayland = dsd_env_value("WAYLAND_DISPLAY").c_str();
    const QByteArray x11 = dsd_env_value("DISPLAY").c_str();
    if (x11.isEmpty() && !wayland.isEmpty() && !wayland.startsWith('/')) {
        text += dsd_env_value("XDG_RUNTIME_DIR").c_str(); // the name is of a socket in it
        text += '/';
    }
    text += wayland;
    text += '\n';
    text += x11;
#endif
    const dsd_env_value config("DSD_NEO_CONFIG");
    if (config.c_str() != nullptr && config.c_str()[0] != '\0') {
        // As the decoder reads it, "~" and "$NAME" expanded.
        char expanded[4096];
        const bool done = dsd_path_expand_user(config.c_str(), expanded, sizeof expanded) == 0;
        text += '\n' + QFileInfo(QFile::decodeName(done ? expanded : config.c_str())).absoluteFilePath().toUtf8();
    }
    return digest(text);
}

SingleInstance::SingleInstance(QStringList folders, QByteArray setting, QObject* parent)
    : QObject(parent), m_folders(std::move(folders)), m_setting(std::move(setting)) {}

SingleInstance::~SingleInstance() {
    for (Place& place : m_places) {
        if (place.server != nullptr) {
            place.server.reset(); // before the lock goes: the next holder makes the same name
            (void)QFile::remove(note_path(place.lock->fileName()));
        }
    }
}

/* @p folder as the system knows it, made when it is missing; empty when it cannot be. On Windows QDir::mkpath() fails when
   another start makes one of the folders above it at the same moment, so it is asked again: each time one more is there. */
QString
SingleInstance::makeFolder(const QString& folder) {
    constexpr int kTries = 20;
    for (int i = 0; i < kTries; i++) {
        if (QDir().mkpath(folder)) {
            return QFileInfo(folder).canonicalFilePath();
        }
    }
    return {};
}

/* The folders, each once: two names can be one folder. */
bool
SingleInstance::findPlaces() {
    m_places.clear();
    QStringList known;
    for (const QString& folder : m_folders) {
        const QString path = makeFolder(folder);
        if (path.isEmpty()) {
            return false;
        }
        if (known.contains(path)) {
            continue;
        }
        known.append(path);
        Place place;
        place.name = server_name(QString::fromLatin1(digest(path.toUtf8())));
        const QString lock = path + QStringLiteral("/window.lock");
        if (is_no_file(lock)) {
            return false; // Qt reads who holds it, which for a pipe never ends
        }
        place.lock = std::make_unique<QLockFile>(lock);
        place.lock->setStaleLockTime(0); // however old, a lock is its process's while that runs
        m_places.push_back(std::move(place));
    }
    return true;
}

/* Every lock, or none and the place whose lock was not to be had: two starts that hold one each would wait for good. */
const SingleInstance::Place*
SingleInstance::takeAll() {
    const auto taken =
        std::find_if(m_places.begin(), m_places.end(), [](const Place& place) { return !place.lock->tryLock(0); });
    if (taken == m_places.end()) {
        return nullptr;
    }
    std::for_each(m_places.begin(), taken, [](const Place& place) { place.lock->unlock(); });
    return &*taken;
}

SingleInstance::Claim
SingleInstance::claim(int waitMs) {
    if (!findPlaces()) {
        return Claim::NoStores;
    }
    const uint64_t start = dsd_realtime_mono_ms();
    QString silent; // who was asked and gave no answer: while it works it can have no room for one more who asks
    for (;;) {
        const Place* taken = takeAll();
        if (taken == nullptr) {
            for (Place& place : m_places) {
                listen(place);
            }
            return Claim::Owner;
        }
        if (taken->lock->error() != QLockFile::LockFailedError) {
            return Claim::NoStores;
        }
        take_over_unfinished(*taken->lock);
        let_come_forward(*taken->lock);
        const QString holder = noted_name(taken->lock->fileName(), taken->name);
        bool reached = false;
        const QByteArray said = ask(holder, &reached);
        if (reached) {
            silent = said.isEmpty() ? holder : QString();
        }
        if (said == "raised") {
            return Claim::Raised;
        }
        if (said == "elsewhere" || dsd_realtime_mono_ms() - start >= static_cast<uint64_t>(waitMs)) {
            return said.isEmpty() && !silent.isEmpty() && silent == holder ? Claim::Starting : Claim::Elsewhere;
        }
        QThread::msleep(kRetryMs); // it is closing, or not listening yet
    }
}

void
SingleInstance::setClosing(std::function<bool()> closing) {
    m_closing = std::move(closing);
}

void
SingleInstance::listen(Place& place) {
    place.server = std::make_unique<QLocalServer>();
    QLocalServer* server = place.server.get();
    connect(server, &QLocalServer::newConnection, this, [this, server] {
        while (QLocalSocket* socket = server->nextPendingConnection()) {
            connect(socket, &QLocalSocket::disconnected, socket, &QObject::deleteLater);
            connect(socket, &QLocalSocket::readyRead, this, [this, socket] { answer(socket); });
            QTimer::singleShot(kRequestMs, socket, [socket] {
                socket->abort();
                socket->deleteLater();
            });
            answer(socket);
        }
    });
    server->setSocketOptions(QLocalServer::UserAccessOption);
    (void)QLocalServer::removeServer(place.name); // left by a holder that crashed: the lock says there is none now
    const QString path = note_path(place.lock->fileName());
    const QFileInfo there(path);
    if (there.isSymLink() || !there.isFile()) {
        (void)QFile::remove(path); // a link would have its target written to, and a pipe is in the way
    }
    QSaveFile note(path); // whole or not at all
    if (!note.open(QIODevice::WriteOnly) || note.write(place.name.toUtf8()) < 0 || !note.commit()) {
        LOG_WARN("Where this window listens could not be noted: %s\n", qPrintable(note.errorString()));
    }
    if (!server->listen(place.name)) {
        LOG_WARN("A second start cannot bring this window forward: %s\n", qPrintable(server->errorString()));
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

/* The answer of the holder that listens at @p name, or nothing when none came in time, however it dribbles in; @p reached is
   whether somebody listens there. */
QByteArray
SingleInstance::ask(const QString& name, bool* reached) const {
    const uint64_t start = dsd_realtime_mono_ms();
    const auto left = [start] {
        const uint64_t spent = dsd_realtime_mono_ms() - start;
        return spent >= static_cast<uint64_t>(kAnswerMs) ? 0 : kAnswerMs - static_cast<int>(spent);
    };
    QLocalSocket socket;
    socket.connectToServer(name);
    if (!socket.waitForConnected(kAnswerMs)) {
        return {};
    }
    *reached = true;
    socket.write(m_setting + '\n');
    socket.flush();
    while (!socket.canReadLine()) {
        const int ms = left();
        if (ms == 0 || socket.bytesAvailable() > kLongestLine || !socket.waitForReadyRead(ms)) {
            return {};
        }
    }
    return socket.readLine(kLongestLine).trimmed();
}

} // namespace dsd_gui
