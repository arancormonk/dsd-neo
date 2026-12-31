// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief What the desktop window asks of the system to show a recording in its folder, and what it says when that does
 * not come up. The test answers in the system's place: no file manager opens.
 */

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QIODevice>
#include <QLatin1String>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
#include <QtGlobal>
#include <dsd-neo/core/managed_share.h>
#ifdef _WIN32
#include <dsd-neo/platform/file_lock.h>
#endif

#ifdef DSD_NEO_GUI_DBUS
#include <QDBusMessage>
#include <QVariant>
#include <QVariantList>
#endif

#include "../test_support/qt_test_paths.h"
#include "decoder_host.h"
#include "decoder_host_desktop.h"
#include "platform_path.h"

using dsd_qt::platform_path;

namespace {

int g_failures = 0;

void
check(const char* label, bool cond) {
    if (!cond) {
        qWarning("FAIL: %s", label);
        g_failures++;
    }
}

/* The host with this in place of the system. */
class Host : public dsd_gui::DecoderHostDesktop {
  public:
    Host() {
        QObject::connect(this, &DecoderHost::showInFolderFailed, this, [this]() { failures++; });
        QObject::connect(this, &DecoderHost::recordingFilesMissing, this,
                         [this](const QStringList& paths) { missing += paths; });
    }

    bool picks = true;
    bool opens = true;
    QStringList picked;
    QStringList opened;
    QStringList missing;
    QStringList started;
    int failures = 0;
    quint64 request = 0;
    using DecoderHostDesktop::notPickedOut;
#ifdef DSD_NEO_GUI_DBUS
    using DecoderHostDesktop::pickOutMessage;
#endif
    using DecoderHostDesktop::revealOnMac;

  protected:
    bool
    openFolder(const QString& folder) override {
        opened.append(folder);
        return opens;
    }

    bool
    pickOutFile(const QString& file, quint64 number) override {
        picked.append(file);
        request = number;
        return picks;
    }

    bool
    startProgram(const QString& program, const QStringList& arguments) override {
        started = QStringList(program) + arguments;
        return opens;
    }
};

bool
make_file(const QString& path) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write("w") == 1;
}

/* A folder of recordings with one in it, new for each case. Without it nothing may be touched: an empty path is the
 * folder the test runs in. */
struct Recorded {
    QTemporaryDir dir;
    QString folder = dir.filePath(QString::fromUtf8("Süd # 100% (1a2b3c4d)"));
    QString file = folder + QStringLiteral("/call 1.wav");

    Recorded() {
        if (!dir.isValid() || !QDir().mkpath(folder) || !make_file(file)) {
            qFatal("no temporary folder");
        }
    }
};

void
test_the_file_is_picked_out() {
    const Recorded recorded;
    Host host;
    host.showInFolder(recorded.file);
    check("the system is asked for the file alone", host.picked == QStringList(recorded.file) && host.opened.isEmpty()
                                                        && host.failures == 0 && host.missing.isEmpty());
    // The file manager was asked, and says later that it did not do it.
    const quint64 first = host.request;
    host.notPickedOut(recorded.file, first);
    check("then the folder opens", host.opened == QStringList(recorded.folder) && host.failures == 0);
    host.showInFolder(recorded.file);
    host.notPickedOut(recorded.file, first);
    check("what an earlier one comes to counts for nothing", host.picked.size() == 2 && host.opened.size() == 1);
}

void
test_the_folder_alone() {
    const Recorded recorded;
    Host host;
    host.picks = false;
    host.showInFolder(recorded.file);
    check("a system that picks nothing out opens the folder",
          host.picked.size() == 1 && host.opened == QStringList(recorded.folder) && host.failures == 0);
    check("the recording goes", QFile::remove(recorded.file));
    host.showInFolder(recorded.file);
    check("the folder of one that is gone opens",
          host.picked.size() == 1 && host.opened.size() == 2 && host.failures == 0);
    check("and the store is told", host.missing == QStringList(recorded.file));
    host.opens = false;
    host.showInFolder(recorded.file);
    check("a file manager that does not start is told", host.failures == 1);
}

void
test_no_folder() {
    const Recorded recorded;
    Host host;
    check("the folder goes", QDir(recorded.folder).removeRecursively());
    host.showInFolder(recorded.file);
    check("that is told", host.failures == 1);
    check("something else has its name", make_file(recorded.folder));
    host.showInFolder(recorded.file);
    check("it is not opened", host.failures == 2 && host.opened.isEmpty() && host.picked.isEmpty());
}

/* On every system: what a Mac is asked. */
void
test_what_a_mac_is_asked() {
    Host host;
    check("the Finder shows it and opens nothing",
          host.revealOnMac(QStringLiteral("/r/Tool.app/call 1.wav"))
              && host.started == QStringList({"/usr/bin/open", "-R", "/r/Tool.app/call 1.wav"}));
    host.opens = false;
    check("one that does not start is told", !host.revealOnMac(QStringLiteral("/r")));
}

void
test_behind_a_link() {
    const Recorded recorded;
    const QString link = recorded.dir.filePath(QStringLiteral("link"));
    if (!QFile::link(recorded.folder, link) || !QFileInfo(link).isDir()) {
        return; // Windows makes a file that only its shell follows
    }
    Host host;
    host.picks = false;
    host.showInFolder(link + QStringLiteral("/call 1.wav"));
    check("the folder opens by the name the recording has", host.opened == QStringList(link) && host.failures == 0);
}

#ifdef DSD_NEO_GUI_DBUS
void
test_what_the_bus_is_asked() {
    const QDBusMessage asked = Host::pickOutMessage(QString::fromUtf8("/r/Süd # 100%/call 1.wav"));
    check("the file manager's own method",
          asked.service() == QLatin1String("org.freedesktop.FileManager1")
              && asked.path() == QLatin1String("/org/freedesktop/FileManager1") && asked.interface() == asked.service()
              && asked.member() == QLatin1String("ShowItems") && asked.signature().isEmpty());
    check("with the file as a URL and no startup id",
          asked.arguments()
              == QVariantList(
                  {QStringList(QStringLiteral("file:///r/S%C3%BCd%20%23%20100%25/call%201.wav")), QString()}));
}
#endif

void
test_only_while_the_programs_share() {
    QTemporaryDir config;
    const Host host;
    if (!config.isValid()) {
        qFatal("no temporary folder");
    }
    check("not for the window alone", !host.showInFolderSupported());
    const dsd_managed_mode mode = dsd_managed_share(platform_path(config.path()).constData(), "desktop window");
    // A file system without locks has nothing to share with.
    check("while they share",
          mode == DSD_MANAGED_NO_LOCKS || (mode == DSD_MANAGED_SHARED && host.showInFolderSupported()));
#ifdef _WIN32
    // It removes no folder with an open file in it: a session that ends while the lock is busy lets the slot go.
    if (mode == DSD_MANAGED_SHARED) {
        dsd_file_lock* lock = nullptr;
        const QByteArray path = platform_path(config.filePath(QStringLiteral("library.lock")));
        check("the lock is free", dsd_file_lock_take(path.constData(), 0, 0U, &lock) == DSD_FILE_LOCK_OK);
        dsd_managed_session_begin();
        dsd_managed_session_end();
        dsd_file_lock_release(lock);
    }
#endif
    check("the folder can be removed", config.remove());
}

} // namespace

int
main(int argc, char** argv) {
    const QCoreApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("dsd-neo-test"));
    QCoreApplication::setApplicationName(QStringLiteral("gui-folder-%1").arg(QCoreApplication::applicationPid()));
    dsd_test_qt_isolate_paths();
    test_the_file_is_picked_out();
    test_the_folder_alone();
    test_no_folder();
    test_behind_a_link();
    test_what_a_mac_is_asked();
#ifdef DSD_NEO_GUI_DBUS
    test_what_the_bus_is_asked();
#endif
    test_only_while_the_programs_share();
    return g_failures == 0 ? 0 : 1;
}
