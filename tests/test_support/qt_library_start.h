// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_TEST_SUPPORT_QT_LIBRARY_START_H
#define DSD_NEO_TEST_SUPPORT_QT_LIBRARY_START_H

#include <QDir>
#include <QLatin1String>
#include <QString>
#include <cstdio>
#include <dsd-neo/app_control/library_start.h>
#include <dsd-neo/core/managed_share.h>
#include <dsd-neo/core/safe_api.h>
#include <dsd-neo/platform/file_lock.h>
#include <string>

#include "../ui/shared_imports_probe.h"

/* Has this program work on the library in the folder @p config, which is made without a record if it is not there, as the
 * window does when it starts. It lasts for the process. False when it does not, as where there are no locks. */
inline bool
dsd_test_start_on_library(const QString& config) {
    const std::string folder = QDir::toNativeSeparators(config).toStdString();
    dsd_library::StartRequest request;
    request.config_dir = folder;
    request.program = "desktop window";
    request.may_make = [] { return dsd_library::Obstacle(); };
    request.make = [folder] { return dsd_library::make_empty(folder); };
    return dsd_library::start(request, nullptr).source == DSD_APP_LISTS_LIBRARY
           && dsd_managed_current_mode() == DSD_MANAGED_SHARED;
}

/* The same for a test that is about the library: what main() returns when there is none, CTest's code for a
 * test that was not run where the file system has no locks and so nobody can share, 1 for anything else, and -1 when the test can go on. */
inline int
dsd_test_library_or_end(const QString& folder, const QString& config) {
    if (shared_imports_has_locks(QDir::toNativeSeparators(folder).toUtf8().constData()) == 0) {
        return shared_imports_not_checked("the shared library: this file system has no locks");
    }
    if (dsd_test_start_on_library(config)) {
        return -1;
    }
    DSD_FPRINTF(stderr, "FAIL: no library could be made\n");
    return 1;
}

/* Windows removes no file that is open, and a program that shares holds its slot until it ends: let it go before the
 * folder @p config is removed, as a session's end does when the lock is busy. */
inline void
dsd_test_leave_library(const QString& config) {
#ifdef Q_OS_WIN
    dsd_file_lock* lock = nullptr;
    (void)dsd_file_lock_take((config + QLatin1String("/library.lock")).toUtf8().constData(), 0, 0U, &lock);
    dsd_managed_session_begin();
    dsd_managed_session_end();
    dsd_file_lock_release(lock);
#else
    (void)config;
#endif
}

/* The file of the store @p name, "saved_systems.json", in the library that this program works on. */
inline QString
dsd_test_library_store(const QString& name) {
    return QDir::fromNativeSeparators(QString::fromUtf8(dsd_managed_config_dir())) + QLatin1String("/library/") + name;
}

#endif
