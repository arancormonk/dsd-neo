// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

/**
 * @file
 * @brief The config folder that the window has together with the terminal program, for the QML cases of
 * `tests/ui/qml_shared` (DSD_QML_TEST_SHARED=1). They read `sharedFolder` for it. What the other program does is done
 * to the files here; two real programs are UI_QT_SHARED_IMPORTS.
 */

#ifndef DSD_NEO_TESTS_UI_QML_SHARED_FOLDER_H
#define DSD_NEO_TESTS_UI_QML_SHARED_FOLDER_H

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileDevice>
#include <QFileInfo>
#include <QIODevice>
#include <QObject>
#include <QString>
#include <QTemporaryDir>
#include <QtGlobal>
#include <cerrno>
#include <cstdint>
#include <dsd-neo/app_control/library.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/platform/file_lock.h>
#include <dsd-neo/runtime/decode_clock.h>
#include <memory>

#include "../test_support/qt_library_start.h"
#include "library_files.h"
#include "shared_lists.h"

class QmlSharedFolder : public QObject {
    Q_OBJECT

  public:
    /** Makes the folder with a library in it and has the window work on that: before any model is made. */
    QmlSharedFolder() {
        if (!m_temp.isValid() || !QDir().mkpath(path(QStringLiteral("imports")))
            || !QDir().mkpath(path(QStringLiteral("library")))
            || !write(QStringLiteral("library/saved_systems.json"), QStringLiteral("[]"))
            || !write(QStringLiteral("library/scan_lists.json"), QStringLiteral("[]"))
            || !write(QStringLiteral("library/decryption_profiles.json"), QStringLiteral("[]"))
            || !write(QStringLiteral("library/settings.json"), QStringLiteral("{}"))
            || !write(QStringLiteral("library/mark"), QStringLiteral("0a0b0c0d0a0b0c0d0a0b0c0d0a0b0c0d"))
            || !dsd_test_start_on_library(m_temp.path())) {
            qFatal("the shared folder could not be made");
        }
        // For the first case: three imports, and nobody can read them before setBusy(false).
        if (!put(QStringLiteral("g.csv"), QStringLiteral("id,mode,name\n1001,A,Dispatch\n"),
                 QStringLiteral("kind = group\nsid = 0\nrows = 1 0\n"))
            || !put(QStringLiteral("k.csv"), QStringLiteral("id,key\n1,12345\n"),
                    QStringLiteral("kind = keysDec\nsid = 0\nrows = 1 0\n"))
            || !put(QStringLiteral("t.csv"),
                    QStringLiteral("id,type,frequency_hz,chan_csv,dwell_ms,activity_hold_ms,notes\n"
                                   "one,tetra-dmo-conventional,433400000,,600,1200,x\n"),
                    QStringLiteral("kind = targets\nsid = 0\nrows = 1 0\n"))) {
            qFatal("the first imports could not be made");
        }
        setBusy(true);
    }

    /** Windows removes no file that is open: the slot goes first, as when a session ends while the lock is busy. */
    ~QmlSharedFolder() override {
        setBusy(false);
        dsd_file_lock* lock = nullptr;
        (void)dsd_file_lock_take(path(QStringLiteral("library.lock")).toUtf8().constData(), 0, 0U, &lock);
        dsd_managed_session_begin();
        dsd_managed_session_end();
        dsd_file_lock_release(lock);
    }

    QmlSharedFolder(const QmlSharedFolder&) = delete;
    QmlSharedFolder& operator=(const QmlSharedFolder&) = delete;

    /** @brief The path of @p name in the folder, as the programs write it. */
    Q_INVOKABLE QString
    path(const QString& name) const {
        return QFileInfo(m_temp.path()).canonicalFilePath() + QLatin1Char('/') + name;
    }

    /** @brief Write @p text to the file @p name, as a program does that takes the lock: nobody reads there then. */
    Q_INVOKABLE bool
    write(const QString& name, const QString& text) const {
        const Turn turn;
        QFile file(path(name));
        const QByteArray bytes = text.toUtf8();
        return file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.flush();
    }

    Q_INVOKABLE QString
    read(const QString& name) const {
        QFile file(path(name));
        return file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : QString();
    }

    /** @brief The import @p name with @p text and @p record beside it, new files each time, as a program puts them
     * there: what is written in place changes no folder's time. */
    Q_INVOKABLE bool
    put(const QString& name, const QString& text, const QString& record) const {
        const Turn turn;
        const QString file = QStringLiteral("imports/") + name;
        return replace(file, text) && replace(file + QStringLiteral(".rr"), record);
    }

    Q_INVOKABLE bool
    remove(const QString& name) const {
        const Turn turn;
        const QString file = path(QStringLiteral("imports/") + name);
        return QFile::remove(file) && QFile::remove(file + QStringLiteral(".rr"));
    }

    /** @brief Whether the import @p name can be read from now on. @return False when nothing takes that right away, as
     * on Windows or from a user who may read all. */
    Q_INVOKABLE bool
    setFileReadable(const QString& name, bool on) const {
        const QString file = path(QStringLiteral("imports/") + name);
        return QFile::setPermissions(file,
                                     on ? QFileDevice::ReadOwner | QFileDevice::WriteOwner : QFileDevice::Permissions())
               && QFileInfo(file).isReadable() == on;
    }

    /** @brief Have the lock between the programs for longer, as one does that hangs, or let it go. */
    Q_INVOKABLE void
    setBusy(bool on) {
        m_busy.reset(on ? new Turn() : nullptr);
        patienceNs() = on ? kNoPatienceNs : kPatienceNs;
    }

    /** @brief The session of this program is over, which the decoder says elsewhere: no file is in use any more. */
    Q_INVOKABLE void
    endSession() const {
        dsd_managed_session_end();
    }

    /** @brief From now on nobody can tell whether a save of the library is in place, which it is; or, with @p on false,
     * everybody can again. With @p unread nothing can be read any more after such a save, until then. */
    Q_INVOKABLE void
    setUncertain(bool on, bool unread = false) const {
        looks() = false;
        staysUnread() = unread;
        dsd_library::step_hook_for_test(on ? &QmlSharedFolder::beforeStep : nullptr);
    }

    /** @brief Have the window's lists read the library again while it cannot be read, which lasts for that once. */
    Q_INVOKABLE void
    loseLists() const {
        dsd_library::step_hook_for_test([](dsd_library::FileStep step, const char* /*path*/) {
            errno = EIO;
            return step == dsd_library::FileStep::Read ? dsd_library::StepFate::Fail : dsd_library::StepFate::Go;
        });
        lookAgain();
        dsd_library::step_hook_for_test(nullptr);
    }

    /** @brief Have the window's lists read the library again, as they do when they see that it changed. */
    Q_INVOKABLE void
    lookAgain() const {
        dsd_qt::SharedLists::instance()->readAgain();
    }

    Q_INVOKABLE bool
    exists(const QString& name) const {
        return QFileInfo::exists(path(name));
    }

    /** @brief No imports, empty stores, and nothing lost. */
    Q_INVOKABLE bool
    clear() const {
        const Turn turn;
        bool done =
            QDir(path(QStringLiteral("imports"))).removeRecursively() && QDir().mkpath(path(QStringLiteral("imports")));
        for (const char* const store : {"saved_systems", "scan_lists", "decryption_profiles"}) {
            done = write(QStringLiteral("library/%1.json").arg(QLatin1String(store)), QStringLiteral("[]")) && done;
        }
        const QString lost = path(QStringLiteral("library/incomplete"));
        return (!QFile::exists(lost) || QFile::remove(lost)) && done;
    }

    /** @brief Whether the settings are away, a folder being in their place, so that nobody can read them. They are read
     * once after it, as the window does when it looks. */
    Q_INVOKABLE bool
    setSettingsAway(bool on) const {
        const QString file = path(QStringLiteral("library/settings.json"));
        const QString away = path(QStringLiteral("settings.away"));
        bool done = false;
        {
            const Turn turn;
            done =
                on ? QFile::rename(file, away) && QDir().mkdir(file) : QDir().rmdir(file) && QFile::rename(away, file);
        }
        if (on) {
            lookAgain();
        }
        return done;
    }

    /** @brief Whether the imports can be listed from now on: with @p on false a file is where the folder was. */
    Q_INVOKABLE bool
    setReadable(bool on) const {
        const QString imports = path(QStringLiteral("imports"));
        const QString away = path(QStringLiteral("away"));
        const Turn turn;
        return on ? QFile::remove(imports) && QDir().rename(away, imports)
                  : QDir().rename(imports, away) && write(QStringLiteral("imports"), QString());
    }

    /** How long a save may take beyond its usual time: reading the lists twice is slow on some machines. While another
     * program has the lock nobody waits for it: the time is up at once. */
    static std::int64_t&
    patienceNs() {
        static std::int64_t now = kPatienceNs;
        return now;
    }

  private:
    static constexpr std::int64_t kPatienceNs = 20000000000;
    static constexpr std::int64_t kNoPatienceNs = -std::int64_t{dsd_library::Library::kWaitMs} * 1000000;

    /* The lock between the programs, once for a function and those it calls: Windows writes no file that is read. */
    class Turn {
      public:
        Turn() {
            if (depth()++ == 0) {
                (void)dsd_managed_lock(0, dsd_realtime_mono_ns() + kWaitNs, &lock());
            }
        }

        ~Turn() {
            if (--depth() == 0) {
                dsd_file_lock_release(lock());
                lock() = nullptr;
            }
        }

        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;

      private:
        static constexpr quint64 kWaitNs = 20ULL * 1000000000ULL;

        static int&
        depth() {
            static int count = 0;
            return count;
        }

        static dsd_file_lock*&
        lock() {
            static dsd_file_lock* held = nullptr;
            return held;
        }
    };

    /* Whether the library is about to look at what it put in place. */
    static bool&
    looks() {
        static bool next = false;
        return next;
    }

    static bool&
    staysUnread() {
        static bool unread = false;
        return unread;
    }

    static dsd_library::StepFate
    beforeStep(dsd_library::FileStep step, const char* /*path*/) {
        errno = EIO;
        if (step == dsd_library::FileStep::Replace) {
            looks() = true;
            return dsd_library::StepFate::DoneButFails;
        }
        const bool fails = step == dsd_library::FileStep::Read && looks();
        looks() = looks() && (!fails || staysUnread());
        return fails ? dsd_library::StepFate::Fail : dsd_library::StepFate::Go;
    }

    bool
    replace(const QString& name, const QString& text) const {
        const QString next = path(QStringLiteral("next"));
        const QString file = path(name);
        return write(QStringLiteral("next"), text) && (!QFile::exists(file) || QFile::remove(file))
               && QFile::rename(next, file);
    }

    QTemporaryDir m_temp;
    std::unique_ptr<Turn> m_busy;
};

#endif /* DSD_NEO_TESTS_UI_QML_SHARED_FOLDER_H */
