// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_TEST_SUPPORT_QT_TEST_PATHS_H
#define DSD_NEO_TEST_SUPPORT_QT_TEST_PATHS_H

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStandardPaths>
#include <QStringList>
#include <QTemporaryDir>

// Windows and macOS find the app-data folders without the environment, so there a test's stores are the folders Qt's
// test mode gives its application name. They outlive the process: an earlier run's are cleared first, this one's last.
#if !defined(Q_OS_UNIX) || defined(Q_OS_MACOS)
class DsdTestQtStores {
  public:
    DsdTestQtStores() {
        for (const auto location : {QStandardPaths::AppDataLocation, QStandardPaths::AppLocalDataLocation,
                                    QStandardPaths::AppConfigLocation, QStandardPaths::CacheLocation}) {
            const QString path = QStandardPaths::writableLocation(location);
            if (!path.contains(QStringLiteral("qttest")) || path.endsWith(QStringLiteral("qttest"))) {
                qFatal("Qt's test mode gave a folder that is not a test's own");
            }
            m_paths.append(path);
        }
        clear();
    }

    ~DsdTestQtStores() { clear(); }

    DsdTestQtStores(const DsdTestQtStores&) = delete;
    DsdTestQtStores& operator=(const DsdTestQtStores&) = delete;

  private:
    // A link goes first and by itself: QDir::removeRecursively() cannot remove a symbolic link to a folder on Windows,
    // and it empties the folder a junction names.
    static void
    removeLinks(const QString& dir) {
        const QFileInfoList entries =
            QDir(dir).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QFileInfo& entry : entries) {
            if (entry.isSymLink() || entry.isJunction()) {
                (void)(QFile::remove(entry.filePath()) || QDir().rmdir(entry.filePath()));
            } else if (entry.isDir()) {
                removeLinks(entry.filePath());
            }
        }
    }

    void
    clear() const {
        for (const QString& path : m_paths) {
            removeLinks(path);
            QDir(path).removeRecursively();
        }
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

#endif
