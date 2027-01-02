// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_TEST_SUPPORT_QT_TEST_PATHS_H
#define DSD_NEO_TEST_SUPPORT_QT_TEST_PATHS_H

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>

// Windows and macOS find the app-data folders without the environment, so there a test's stores are the folders Qt's
// test mode gives its application name, which gets the process id: two runs at once share none. They outlive the
// process, so what an earlier run left under the same name is cleared first, and this run's own last.
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
class DsdTestQtStores {
  public:
    DsdTestQtStores() : m_paths(foldersOf(QString::number(QCoreApplication::applicationPid()))) {
        clear(m_paths);
        for (const QString& path : m_paths) {
            if (QFileInfo::exists(path)) {
                qFatal("an earlier run's test stores could not be removed");
            }
        }
        // The default stores too: the native ones are the registry and the user's preferences.
        QSettings::setDefaultFormat(QSettings::IniFormat);
    }

    ~DsdTestQtStores() { clear(m_paths); }

    DsdTestQtStores(const DsdTestQtStores&) = delete;
    DsdTestQtStores& operator=(const DsdTestQtStores&) = delete;

    // The folders of the run @p id, the app's data first. The application's name has the id in it from now on. Test mode
    // has to be on. For programs of one test that share them, since each has a process id of its own.
    static QStringList
    foldersOf(const QString& id) {
        const QString name = QCoreApplication::applicationName();
        if (!name.contains(id)) {
            QCoreApplication::setApplicationName(name + QLatin1Char('-') + id);
        }
        QStringList paths;
        for (const auto location : {QStandardPaths::AppDataLocation, QStandardPaths::AppLocalDataLocation,
                                    QStandardPaths::AppConfigLocation, QStandardPaths::CacheLocation}) {
            const QString path = QStandardPaths::writableLocation(location);
            const qsizetype root = path.lastIndexOf(QStringLiteral("qttest/")); // the folder test mode adds
            if (root < 0 || !path.mid(root).contains(id)) {
                qFatal("Qt's test mode gave a folder that is not a test's own");
            }
            // Nothing is cleared through a link, whoever made it.
            for (QString at = path; at.size() > root; at = QFileInfo(at).path()) {
                if (isLink(QFileInfo(at))) {
                    qFatal("a folder of Qt's test mode is a link; remove it by hand");
                }
            }
            paths.append(path);
        }
        return paths;
    }

    static void
    clear(const QStringList& paths) {
        for (const QString& path : paths) {
            if (QFileInfo(path).isDir() && !isLink(QFileInfo(path))) {
                removeFolder(path);
            }
        }
    }

  private:
    static bool
    isLink(const QFileInfo& info) {
        return info.isSymLink() || info.isJunction();
    }

    // One entry at a time: QDir::removeRecursively() cannot remove a symbolic link to a folder on Windows, and it
    // empties the folder a junction names.
    static void
    removeFolder(const QString& dir) {
        const QFileInfoList entries =
            QDir(dir).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QFileInfo& entry : entries) {
            const QString path = entry.filePath();
            if (entry.isDir() && !isLink(entry)) {
                removeFolder(path);
            } else if (!QFile::remove(path) && isLink(entry)) {
                (void)QDir().rmdir(path);
            }
        }
        (void)QDir().rmdir(dir);
    }

    QStringList m_paths;
};
#endif

// Keep all desktop test stores disposable, including fixed-name QSettings stores. Called once the test has set its
// organization and application names.
inline void
dsd_test_qt_isolate_paths() {
    static QTemporaryDir directory;
    if (!directory.isValid()) {
        qFatal("Could not create temporary Qt test storage");
    }
#if defined(Q_OS_UNIX) && !defined(Q_OS_MACOS)
    QStandardPaths::setTestModeEnabled(false);
    qputenv("XDG_DATA_HOME", directory.path().toUtf8());
    qputenv("XDG_CONFIG_HOME", directory.path().toUtf8());
    qputenv("XDG_CACHE_HOME", (directory.path() + "/cache").toUtf8());
#else
    QStandardPaths::setTestModeEnabled(true);
    static DsdTestQtStores stores;
#endif
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory.path());
}

// For a test that starts sessions on the default sound output. libpulse makes a runtime folder, in the temp folder of
// whichever test comes first wherever XDG_RUNTIME_DIR is unset, and leaves it. It gets one that is removed at the end,
// and a server that does not exist, so no test plays on the machine it runs on.
inline void
dsd_test_qt_isolate_sound_server() {
    static QTemporaryDir directory;
    if (!directory.isValid()) {
        qFatal("Could not create a temporary folder for the sound server");
    }
    qputenv("PULSE_RUNTIME_PATH", QFile::encodeName(directory.path()));
    qputenv("PULSE_SERVER", "unix:/nonexistent/dsd-neo-test"); // libpulse takes a space in it for another server
}

#endif
